---
title: "SCL, TLB, SMMU and the Linux-like OS on Pico 2 / WeAct RP2350B (no PSRAM): a loud-and-clear synthesis"
subtitle: "What each subsystem is for, where it lives, how it works, and its dimensions, limits and plain-English meaning in /home/dan/Downloads/PICO2/mmu-pico2 (branch code-in-flash)"
date: "21 December 2026"
---

# How to read this document

This is a synthesis of the whole `PICO2/mmu-pico2` tree at
`/home/dan/Downloads/PICO2/mmu-pico2` (branch `code-in-flash`).
It pulls together the **TLB**, the **SMMU**, the **Linux-like OS layer**,
**SCL** (the runtime ELF linker/loader), and the memory and storage system
they all use, for the two active **no-PSRAM** board profiles:

- **`pico2`** (default): standard Raspberry Pi Pico 2, RP2350A, **4 MB
  QSPI Flash**, 520 KB SRAM, no PSRAM, microSD over SPI0, `os_config.json`;
- **`weact-rp2350`**: WeAct RP2350B Core Board, **16 MB QSPI Flash**,
  520 KB SRAM, no PSRAM, same pins, `os_config-weact-rp2350.json`.

The four questions answered for each part are:

1. **What for / why does it exist?**
2. **Where is it in the code?**
3. **How does it work?**
4. **Where does its data live — Flash, SRAM or microSD — and what are its
   dimensions, measurements and limits?**

Where older prose in the repository disagrees with the current code,
configuration JSON, linker maps or built binaries, the code and build
artifacts win; the main reconciliations are listed in Section 12.

> **In plain English — what this whole project does.**
> The RP2350 is a fast microcontroller; it has ordinary RAM (SRAM) and
> Flash, but no hardware unit that translates program addresses (an MMU)
> and no hardware SMMU. `libtlb_smmu` creates a *software* memory manager:
> a protected “fake memory” range is set aside, every access to it makes
> the CPU stop and ask the library to do the load/store, and the library
> keeps the real data in 4 KB pieces of SRAM, moving cold pieces to the
> microSD card when SRAM is full. On top of that, µOS++ provides threads
> and scheduling, and `main.cpp` provides a small Unix-like shell that can
> load relocatable `.elf` applications from the SD card, link them in the
> right addresses, and run them. Both ARM and RISC-V programs can run: the
> OS boots as one ISA, and can hot-switch Core 1 to the other ISA for
> guest apps. There is **no PSRAM** on these boards, so the old
> PSRAM-specific storage tier from the upstream Waveshare board is
> compiled out.

## The system in one page

- **The RP2350 has no hardware MMU and no hardware SMMU.** `libtlb_smmu`
  supplies a software MMU: a hardware-protected trap window, a 2-level page
  table in 96 KB of SRAM, a software translation cache (the “Soft-TLB”),
  page-in/page-out to the optional SD swap partition, and a POSIX-style
  virtual-memory API.
- **VRAM is a view, not a memory chip.** The **32 MB** virtual window
  `0x60000000`–`0x61FFFFFF` is backed by 4 KB pages that are alive only in
  **SRAM frames**. Cold dirty pages are written to the optional raw
  microSD Partition 2. There is **no PSRAM fast swap tier**. Code never
  executes from VRAM.
- **µOS++ IIIe SMP is the real-time kernel underneath.** It provides two
  cores, threads, scheduler, mutexes and a shared SMP ready list. The
  RP2350's second core can be hot-switched between the Arm and RISC-V
  sockets.
- **`tests/rp2350-unix-lite/main.cpp` is the Unix-like OS layer.** It adds
  the shell, process table and lifecycle, FAT32 file access on SPI0, virtual
  terminals over one UART, named shared memory, the flash app store, the
  µOS++ API for native ARM apps, and the per-process C/C++ runtime. It is
  a Unix-like environment, not a Linux kernel and not binary-compatible
  with Linux executables.
- **One source builds four images.** Two roots: the **ARM root** runs both
  cores as Cortex-M33, and the **RISC-V root** runs both cores as Hazard3.
  Two profiles: `pico2` (4 MB flash) and `weact-rp2350` (16 MB flash). An
  app of the other ISA runs as a guest on Core 1 under a small supervisor:
  `rv_sup` on the ARM root or `arm_sup` on the RISC-V root.
- **Every app is an ELF relocatable object (`ET_REL`), not a linked
  executable.** Every library is also an `ET_REL` `.lib` file. **SCL's
  `scl::reloc`** measures, places, resolves, relocates, sorts unwind
  tables and streams linked code and exports into the **flash app store**
  at `exec` time.
- **Flash** is 4 MB on `pico2` or 16 MB on `weact-rp2350`. Both hold the
  kernel image (executed **XIP** — execute in place — from Flash), the
  RISC-V guest C++ runtime at `0x102F0000`, and a **flash app store**:
  - `pico2`: **1 MB** at `0x10300000`–`0x103FFFFF` (streamed app cache,
    raw `.lib` copies, fixed-VA shared units; **data files disabled**);
  - `weact-rp2350`: **12 MB** at `0x10400000`–`0x10FFFFFF` (the same
    plus data files / `flash put` enabled).
- **SRAM (520 KB)** holds the hot MMU engine, kernel data/stacks/heap,
  the process table, guest supervisor/mailbox, a **24 KB SRAM
  cache-globals region**, the **32 KB swap bitmap**, a **48-table / 96 KB
  SRAM page-table pool**, and one **shared SRAM storage** (224 KB ARM /
  192 KB RISC-V on `pico2`, 224/192 KB WeAct) divided
  at run time between TLB frames and the variable-size process pool.
- **There is no PSRAM.** All PSRAM-dependent features (PSRAM app area,
  fast swap tier, PSRAM heap, PSRAM library windows, cached/uncached QMI
  aliases, PSRAM DMA) are compiled out by `PICO2_NO_PSRAM=1`. PSRAM keys
  remain in both JSON files only because the configuration schema is
  shared with the upstream board.
- **microSD over SPI0** holds the apps, libraries and user files on FAT32
  Partition 1, and an optional 1 GB raw cold-swap partition on Partition 2.
- **Two kinds of shared-library placement exist.**
  - Ordinary self-contained libraries and app-importing libraries are
    linked together with the app in the app's flash extent, with their globals in the app's SRAM
    cache-globals block. **There is no per-slot PSRAM library window on
    this no-PSRAM build.**
  - A self-contained library marked `.unix_share` becomes one global
    `FK_LIBSHARE` entry per ISA: one flash code copy and one initial data
    template, with **private copy-on-write data pages at a fixed virtual
    address** in the 4 MB window `0x61B00000`–`0x61EFFFFF`. That uses the
    SMMU trap mechanism, so every writable library-global access is slow
    and trapped; it is deliberately opt-in for cold, state-light
    libraries.

## Words used below (plain-English primer)

| Word | Meaning here |
|---|---|
| **Root** | The ISA the kernel image runs on most of the time: ARM root (2 × Cortex-M33) or RISC-V root (2 × Hazard3) |
| **Native app** | An app whose ISA matches the root; µOS++ runs it as normal threads on either core |
| **Guest app** | An app of the other ISA; it runs only on Core 1 under the guest supervisor |
| **VRAM / virtual memory (`vmem`)** | The 32 MB range of *fake* addresses `0x60000000`–`0x61FFFFFF` that each process sees. A program can use any address in it, but the data really lives in 4 KB SRAM frames (or swap). `vmem-arm.elf` / `vmem-riscv.elf` are the stock stress apps that touch a large VRAM working set to exercise swapping. |
| **Page / frame** | A **page** is a 4 KB slice of virtual address space (e.g. `0x60123000`–`0x60123FFF`); a **frame** is the real 4 KB piece of SRAM that currently holds that page. |
| **Page table / PTE** | A small table that records, for each page, whether it is in SRAM, in swap, or not yet mapped, and which SRAM frame or swap slot holds it. A **PTE** (Page Table Entry) is one 8-byte row of that table. |
| **TLB / Soft-TLB** | A tiny lookup cache of recently translated `(process, page)` pairs. A **hit** means “already know which SRAM frame this page uses”; a **miss** means “walk the page tables”. This is software in SRAM, not a hardware TLB. |
| **ASID** | Address-Space ID: a 16-bit number naming each process's private virtual address space, so TLB entries from different processes cannot be confused. ASID 0 is the shared kernel/global space. |
| **SMMU** | Here, the software memory-management subsystem in `libtlb_smmu`, not an Arm hardware SMMU. |
| **Trap / emulate** | The hardware blocks access to the VRAM window and raises a fault. The fault handler inspects the instruction, finds the real SRAM frame, performs the load/store itself, advances the program counter, and returns. The app never notices. |
| **Swap page / swap slot** | When SRAM is full, a dirty VRAM page is copied to a 4 KB **swap slot** — on this port, a slot in raw microSD Partition 2 (there is no PSRAM swap tier). The PTE is marked `SWAPPED` and remembers the slot number; a later access copies the page back into an SRAM frame. |
| **Swap bitmap** | A compact table of **bits**, one bit per 4 KB swap slot: `1` = slot is occupied, `0` = slot is free. The allocator scans it to find a free slot; it stores no page data itself. |
| **CPU vs DMA** | **CPU** is the code doing loads/stores/emulation; **DMA** is a separate hardware copy engine that moves bytes without CPU instructions. On the upstream PSRAM board, DMA copied PSRAM swap pages. Here there is no PSRAM, so the active SD swap path is copied through the CPU/SPI0 driver; the PSRAM/DMA backend code remains in the tree only for the upstream reference build. |
| **Shared region** | A virtual range deliberately mapped at the **same address** in more than one process. There are two kinds here: (1) **global named SHM** at `0x61F00000`–`0x61FFFFFF` (1 MB, ASID 0): the same physical pages are truly shared read/write between processes, with coherent emulated atomics; (2) **fixed-VA `.unix_share` data** at `0x61B00000`–`0x61EFFFFF`: the same **virtual address** in every process, but each process gets its own private copy-on-write pages, so writes are not shared. |
| **Copy-on-write (CoW)** | Several processes can start from one read-only flash template or zero-filled shared page. The first time a process writes, the kernel gives it a private SRAM copy; later writes stay private. |
| **VMA** | Virtual Memory Area descriptor: one contiguous mapped virtual range with protection and source type. Each process can hold up to 85 in this tree. |
| **XIP** | Execute In Place: CPU fetches instructions directly from QSPI Flash through a small cache, using Flash as code storage instead of copying code into RAM first. |
| **ET_REL** | A relocatable ELF object produced by the compiler (`gcc -r`). It has code and symbols but no final addresses; a loader must place it and patch relocations at run time. |
| **Relocation** | A record in an `ET_REL` file saying “once you place this code at address X, patch this instruction/data word to point at symbol Y”. SCL applies these patches. |
| **Slot** | One of the process-table entries (`max_procs = 3` on `pico2`, `5` on `weact-rp2350`); it is bookkeeping, not a fixed memory partition. |
| **Extent** | One contiguous 4 KB-aligned region reserved in the flash app store for a cached app, library file, shared unit or data file. |
| **`FK_*`** | Flash-store entry kind: `FK_APP` (cached linked app), `FK_DATA` (data file, WeAct only), `FK_LIBFILE` (raw `.lib` copy), `FK_LIBSHARE` (global fixed-VA shared unit). `FK_LIBUNIT` is the upstream per-slot PSRAM-window kind, retained in the format but not created on this no-PSRAM path. |
| **Superblock / directory copy** | The first 64-byte slot of a 16 KB directory copy; it stores generation and per-sector CRCs. The OS keeps two alternating 16 KB copies so a power cut during a directory update leaves one valid copy. |

> **In plain English — “bitmap”, “region”, “frame”, “slot”.**
> A **bitmap** is just a row of on/off bits; here each bit answers one
> yes/no question: “is this 4 KB swap slot in use?” A **region** in this
> document is a named range of addresses (e.g. the fixed shared-library
> data window, or the global SHM window). A **frame** is a real 4 KB
> physical memory block in SRAM. A **slot** is a numbered entry in a
> table — it may be a process slot, a page-table slot, or a swap slot,
> depending on the sentence; the context says which table.

# 1. Hardware and fixed platform numbers

## 1.1 The two build profiles (`pico2` and `weact-rp2350`)

| Item | `pico2` (default) | `weact-rp2350` |
|---|---|---|
| Board | Standard Raspberry Pi Pico 2 (RP2350A) | WeAct RP2350B Core Board (RP2350B) |
| Flash | **4 MB** QSPI at `0x10000000`–`0x103FFFFF` | **16 MB** QSPI at `0x10000000`–`0x10FFFFFF` |
| SRAM / PSRAM | 520 KB / **none** | 520 KB / **none** |
| Clock | 250 MHz (`SYS_KHZ = 250000`) | same |
| UART0 console | GPIO0 TX, GPIO1 RX, 115200 8N1 | same |
| Status LED | GPIO25 | GPIO25 |
| microSD wiring | **SPI0** GPIO16 MISO, GPIO17 CS, GPIO18 SCK, GPIO19 MOSI, default **12 MHz** | same |
| Presets / build folders | `arm`, `riscv` → `build/arm`, `build/riscv` | `weact-arm`, `weact-riscv` → `build/weact-arm`, `build/weact-riscv` |
| JSON parameters | `os_config.json` | `os_config-weact-rp2350.json` |
| `PICO2_NO_PSRAM` | `ON` (`1`) | `ON` (`1`) |
| `max_procs` / `guest_max_tasks` | **3 / 3** | **5 / 5** |
| Default main stack / heap / thread stack | **8 / 4 / 2 KB** | **12 / 6 / 3 KB** |
| `uos_threads_per_proc` (ARM root only) | 1 | 2 |
| TLB thread binds (`MAX_PROC_SLOTS × (2 + uos_threads_per_proc)`, `MAX_PROC_SLOTS` = 16) | 48 | 64 |
| `DL_EXIDX_MAX` (`max(16, 4 × MAX_PROC_SLOTS)`) | 64 | 64 |
| SRAM arena (`frames_kb + pool_kb`) | 224 KB ARM / 192 KB RISC-V | 224 KB ARM / 192 KB RISC-V |
| Frames when pool empty (arena / 4 KB) | 56 ARM / 48 RISC-V | 56 ARM / 46 RISC-V |
| TLB floor `frames_min_kb` | 64 KB = 16 frames | 64 KB = 16 frames |
| SRAM process pool maximum | **160 KB ARM / 128 KB RISC-V** | **160 KB ARM / 128 KB RISC-V** |
| L2/L1/VMA table pool / VRAM window | 48 × 2 KB = **96 KB SRAM** / **32 MB** | same |
| Fixed shared-VA data window | **4 MB** `0x61B00000`–`0x61EFFFFF` | same |
| Shared memory window | **1 MB** `0x61F00000`–`0x61FFFFFF` | same |
| SRAM cache-globals region | **24 KB** (`flash_cache_globals_kb`) | **24 KB** |
| Flash app cache | enabled (streamed SCL patch 0007) | enabled |
| Flash data files (`flash put`, `flash_map`) | **disabled** (`flash_data_files=0`) | **enabled** (`=1`) |
| `.lib` file cache | enabled | enabled |
| App store | **1 MB at `0x10300000`** | **12 MB at `0x10400000`** |
| Default seeded files (`APPS=all`) | **64** (38 apps + 26 `.lib`; + `README.TXT`) | **64** (same) |
| Default 64-seed image end (before 25 December 2026) | ARM `0x100fd9d0`, RISC-V `0x101106b8` | ARM `0x100fe4d0`, RISC-V `0x10111228` |
| Link headroom | ARM 16,376 B spare (`__StackTop` `0x20078008`); RISC-V heap 49,584 B | ARM 16,216 B (`0x200780a8`); RISC-V heap 49,456 B |
| Board validation (boot self-test, `--all`) | 219 pass / 0 fail ARM, 219 / 0 RISC-V (28 December 2026, `--all` and the test apps) | 219 pass / 0 fail ARM, 219 / 0 RISC-V (28 December 2026, `--all` and the test apps) |

> **In plain English — ARM vs RISC-V in one build.**
> The RP2350 has two CPU “sockets”; each socket can boot as Arm Cortex-M33
> or as Hazard3 RISC-V, chosen by the `ARCHSEL` register. A *root* image
> runs the OS on both cores in one ISA (ARM root or RISC-V root). When an
> app of the other ISA starts, Core 1 is taken offline, reset into the
> other ISA, and runs a tiny supervisor (`rv_sup` or `arm_sup`) that loads
> and runs the guest app. Core 0 stays in the root ISA and does all the
> privileged work. `pico2` and `weact-rp2350` are simply two configuration
> profiles of the same source: different flash size, process limit,
> memory defaults and app store.

## 1.2 SRAM: 520 KB total, lower 512 KB used

The RP2350 has 520 KB SRAM at `0x20000000`–`0x20081FFF`. The linker
scripts reserve the top 8 KB (`0x20080000`–`0x20081FFF`) and put the
guest-supervisor/mailbox area at top of the lower 512 KB.

| Region | `pico2` ARM | `pico2` RISC-V | `weact-rp2350` ARM | `weact-rp2350` RISC-V |
|---|---:|---:|---:|---:|
| `.data` + hot MMU code | 26,016 B (`0x20000000`–`0x200065a0`) | 31,136 B (`0x20000000`–`0x200079a0`, with the kernel's trap entry) | 26,016 B (`0x20000000`–`0x200065a0`) | 31,136 B (`0x20000000`–`0x200079a0`) |
| `.bss` start / end | `0x20007000`–`0x2006e008` (412.0 KiB) | `0x20008000`–`0x20069e50` (391.6 KiB) | `0x20007000`–`0x2006e0a8` (412.2 KiB) | `0x20008000`–`0x20069ed0` (391.7 KiB) |
| `s_sram` shared storage | 224 KB (56 frames) | 192 KB (48) | 224 KB (56) | 192 KB (48) |
| 24 KB SRAM cache globals (`s_sram_cdata_storage`) | `0x2003f000`–`0x20045000` | `0x20009fa0`–`0x2000ffa0` | `0x2003f000`–`0x20045000` | `0x20009fa0`–`0x2000ffa0` |
| process table `s_procs` | 16 pointers, 64 B (`0x20046b70`); each descriptor (~0.9 KB) comes from the pool | 64 B (`0x200121a4`) | 64 B (`0x20046b70`) | 64 B (`0x200121c4`) |
| 96 KB page-table pool (`g_l2_sram`, 48 × 2 KB) | `0x20054cfc`–`0x2006ccfc` | `0x200454cc`–`0x2005d4cc` | `0x20054d9c`–`0x2006cd9c` | `0x200454cc`–`0x2005d4cc` |
| 32 KB swap bitmap (`g_swap_bitmap[8192]`) | `0x2004cac4`–`0x20054ac4` | `0x2005d4cc`–`0x200654cc` | `0x2004cb64`–`0x20054b64` | `0x2005d4cc`–`0x200654cc` |
| `tlb_g` kernel MMU state | 7,940 B (`0x20049038`) | 7,940 B (`0x200432b0`) | 7,940 B (`0x200490b8`) | 7,940 B (`0x200432b0`) |
| µOS++ heap | 32 KB `0x2006e008`–`0x20076008` | 49,584 B `0x2006de50`–`0x2007a000` | 32 KB `0x2006e0a8`–`0x200760a8` | 49,456 B `0x2006ded0`–`0x2007a000` |
| boot stack / IRQ stack | 8 KB boot (`0x20076008`–`0x20078008`) | 8 KB IRQ + 8 KB boot (`0x20069e50`–`0x2006de50`) | 8 KB boot (`0x200760a8`–`0x200780a8`) | 8 KB IRQ + 8 KB boot (`0x20069ed0`–`0x2006ded0`) |
| spare to top reserve | 16,376 B to `0x2007c000` | none separately; heap is the remainder | 16,216 B to `0x2007c000` | none separately; heap is the remainder |
| top reserve | 16 KB `0x2007c000`–`0x20080000`: `rv_sup` 8 KB slot (`0x2007c000`, 6,140 B), 4 KB gap, mailbox 1 KB `0x2007f000`, guest stack 3 KB | 24 KB `0x2007a000`–`0x20080000`: `arm_sup` 20 KB slot (20,224 B), mailbox 1 KB, guest stack 3 KB | same 16 KB | 24 KB: `arm_sup` 20 KB slot (20,228 B), mailbox, guest stack |
| top 8 KB | `0x20080000`–`0x20081fff` unused | same | same | same |

Other `.bss` around the large objects includes the shared exidx register
arrays, guest-proxy stack (4 KB), scan tables, `tlb_g`, Core 1/shell
stacks, SHM table and cache/store/loader state. The exact addresses are in
each build's `rp2350-unix-lite.map` / `rp2350-unix-mixt-rv.map` file; the
table above is from the current `--all` (76-seed) builds.

> **In plain English — why SRAM is split into an “arena” and a “pool”.**
> All of these objects are in the same physical SRAM chip, but only a
> few of them are fixed forever. The 96 KB page-table pool, 32 KB swap
> bitmap and 24 KB cache-globals region are permanent arrays in `.bss`
> (their sizes are set at build time). The **`s_sram` arena** is a
> different trick: at boot, all 224 KB (or 192 KB) is one region;
> when no app is running it all acts as 4 KB TLB page frames, and when an
> app needs heap or stack memory, the process pool takes 4 KB pages away
> from the TLB down to a guaranteed **64 KB floor**. So the line between
> “TLB frames” and “process pool” moves at run time; the sum is fixed.
>
> A **heap** is the area `malloc`/`new` grows into; a **stack** is the
> area used by function calls and local variables. In this OS they are
> separate pools for cached apps (see §4.3.4); a stack never moves or
> grows in place, because SRAM has no hardware address translation.
>
> **Link headroom**: the linker writes the code/static data up to a known
> address and leaves a gap before the reserved supervisor area. On ARM
> that gap is the 16,376 B / 16,216 B after the boot stack; on RISC-V the
> gap is the µOS++ heap (49,584 B / 49,456 B) above the last static byte.
> This is where a new static array would have to fit.

## 1.3 Flash: 4 MB (Pico 2) or 16 MB (WeAct)

Both images are linked for QSPI Flash at `0x10000000`; the linker `FLASH`
length is `flash_mb` from the selected profile JSON. Kernel code, read-only
data and the embedded seed arrays execute **XIP** through the RP2350's
16 KB XIP cache. Only hot `libtlb_smmu` code/emulation, `.data`,
`.data.ramfunc` (the flash writer), the SRAM-resident startup pieces and
similar hot objects are copied to SRAM; the main kernel body stays in
Flash.

| Flash range | `pico2` (4 MB) | `weact-rp2350` (16 MB) |
|---|---|---|
| Kernel image | `0x10000000`–`0x100fd9d0` ARM (1014.5 KiB), `0x101106b8` RISC-V (1089.7 KiB) with default 64 seeds | `0x10000000`–`0x100fe4d0` ARM (1017.2 KiB), `0x10111228` RISC-V (1092.5 KiB) |
| `rv_sup_xip` slot | `0x102f0000`–`0x10300000`, 64 KB slot; **38,320 B used** (ARM root only) | same `0x102f0000`; same 38,320 B |
| Gap / free flash | headroom between kernel end and `0x102f0000`, then `0x102f8448`–`0x10300000` (~30 KB before store) | much larger gap before `0x102f0000` and then to `0x10400000` |
| App store | **1 MB** `0x10300000`–`0x103fffff` | **12 MB** `0x10400000`–`0x10ffffff` |
| Directory copies | two 16 KB copies at `0x10300000` and `0x10304000` | two 16 KB copies at `0x10400000` and `0x10404000` |
| Extent area | `0x10308000`–`0x103ff000` (988 KiB usable) | `0x10408000`–`0x10fff000` (~11.965 MiB usable) |
| Last sector | `0x103ff000`–`0x103fffff` 4 KB writer scratch/test | `0x10fff000`–`0x10ffffff` 4 KB scratch/test |
| Data files | disabled (`flash_data_files=0`: `flash put` refuses) | enabled (`flash_data_files=1`) |
| App cache / `.lib` cache | both enabled | both enabled |

The default 64-seed set is: 14 built-in apps (`hello`, `vmem`, `smp`,
`prod`, `cons`, `quiet`, `case` × 2 ISAs), 6 solvers (`mat-arm/rv`,
`smp_mat_clean_arm/rv`, `smp_mat_cpp_arm/rv`), 2 `shm_cpp` apps
(`shm_cpp_prod-arm.elf`, `shm_cpp_cons-riscv.elf`), 16 shared-library
test apps (`sa`, `sb`, `sh-cppsh`, `cb`, `shx`, `myl-fmif-myl1-myl2`,
`pc-prov-cons`, `alt` × 2 ISAs) and 26 `.lib` fixtures (13 names × 2 ISAs:
`shp`, `shq`, `shc`, `cppsh`, `cbk`, `fmif`, `myl1`, `myl2`, `prov`,
`cons`, `alt1`, `alt2`, `m`). `README.TXT` is written separately at boot. The optional
`huge` fixture (8,000 functions + 32,768-word table, 587,388 B ARM /
687,192 B RISC-V ELF files) is **not** in the default seed; it is built
with `make -C tests/rp2350-unix-mixt/huge` and either copied to the card
or embedded with `shell.sh --app`.

> **In plain English — what “XIP”, “app store”, “directory”, “extent”,
> “superblock” and “CRC” mean here.**
> **XIP** means the CPU fetches instructions directly from Flash, using a
> 16 KB instruction/data cache; it does not have to copy the program into
> SRAM first. **Flash** can only be erased in 4 KB sectors and programmed
> in 256 B pages, and it wears out after many erases, so the OS writes it
> carefully and rarely.
>
> The **app store** is a reserved slice of Flash used as a persistent
> cache plus (on WeAct only) a small file store. It is not a RAM
> filesystem: it holds raw linked code/data blobs, each inside a
> 4 KB-aligned **extent** (a reserved span of sectors). A small **header**
> in the first sector of the extent records sizes, CRCs, entry point,
> constructors and globals layout. The **directory** is the index of
> entries: two 16 KB copies are kept so a power loss while writing one
> copy leaves the other intact. Each copy has 256 slots of 64 bytes;
> slot 0 is the **superblock** (generation number + CRC32 of each of the
> four 4 KB sectors in the copy), and slots 1–255 are usable entries.
> A **CRC32** is a checksum of the bytes; if a sector/entry does not
> match its stored checksum, it is considered torn/invalid and ignored.
> **Data files** are an extra feature that lets `flash put` store user
> files there (enabled only on `weact-rp2350` because it has 12 MB of
> store).

## 1.4 microSD: two partitions over SPI0 at 12 MHz

| Partition | Type | Use | Details |
|---|---|---|---|
| Partition 1 | FAT32 (`RP2350DATA`, MBR type `0x0C`) | apps `*.elf`, libraries `*.lib`, user files, data source files for `flash put` | long names up to 63 characters; FAT32 driver in `fat32.cpp`; one 512-byte sector cache; required at boot (FAT mount failure is fatal) |
| Partition 2 | raw Linux-swap type `0x82`, optional | cold VRAM swap pages | MBR-discovered; minimum 16 MiB (`secs >= 32768`); backend capped at 1 GiB; top 256 KB reserved (1,024 MiB partition → 262,080 usable slots); first/last 64 KB scrubbed at boot |

**Wiring:** external SPI0 adapter on both profiles: MISO=GPIO16, CS=GPIO17,
SCK=GPIO18, MOSI=GPIO19; SPI0 base `0x40080000`, reset bit 18; default
**12 MHz** validated on the Pico 2 wiring. LED GPIO25 flickers during
SD transfers. PIO 4-bit SDIO is rejected at configure time for this board
(`SD_PIO_SDIO=ON` is a fatal error). The card is independent of QSPI
Flash (separate controller pins).

> **In plain English — FAT32 vs raw swap, and what the swap bitmap is.**
> Partition 1 is a normal FAT32 filesystem, so you can put `.elf`, `.lib`
> and user files on it with a PC card reader. Partition 2 is **not** a
> filesystem: it is one big raw scratch area divided into 4 KB **swap
> slots**, used only to hold copies of VRAM pages evicted from SRAM.
> The OS finds Partition 2 from the MBR (the little partition table at
> sector 0 of the card) and never formats or mounts it.
>
> The **swap bitmap** is the allocator's bookkeeping for those slots:
> one bit per slot, 0 = free, 1 = in use. It is 32 KB in SRAM (8,192
> 32-bit words = 262,144 bits), enough to track the 1 GB maximum. On
> this no-PSRAM port the bitmap is a fixed SRAM array, not placed in
> PSRAM; at boot `tlb_init` clears it (all slots free) and
> `tlb_sd_clean_swap` zeroes the first and last 64 KB of the partition as
> a sanity scrub. When a dirty page is evicted, `swap_alloc_l` finds a
> clear bit with a circular rover and writes the 4 KB page (8 sectors,
> `CMD25`); when the page is later read back (`CMD18`), `swap_free_l`
> clears the bit. If Partition 2 is absent, the OS still boots and runs
> using only the arena's resident SRAM frames.
>
> **CPU vs DMA:** here the swap copy is performed by the CPU through the
> SPI0 controller; there is no PSRAM and no DMA swap backend in the
> active build. The upstream PSRAM board used DMA channel 0 with the
> uncached PSRAM alias; that code is compiled out here.

No Pico 2-specific SD throughput benchmark is recorded in the repository.
The `sdbench` shell command exists (it copies and verifies 256 KB over
SPI0); the upstream 41.66 MHz SPI1 numbers (for example 3.44 MB/s) do
**not** apply to this 12 MHz SPI0 port and should not be quoted as Pico 2
measurements.

## 1.5 PSRAM: none on the active profiles

Both JSON profiles set `PICO2_NO_PSRAM=1`; the PSRAM-dependent features
from the upstream Waveshare RP2350-PiZero board are compiled out:

- no PSRAM bring-up/QMI tuning; `tlb_uos_psram_ok()` is always false,
  `g_psram_hz` is 0;
- no cached (`0x11000000`) / uncached (`0x15000000`) PSRAM memory windows;
- no PSRAM app area, no PSRAM fast-swap tier, no PSRAM heap area, no
  per-slot PSRAM library windows, no PSRAM DMA swap backend;
- the PSRAM keys in the JSON (`app_area_*`, `lib_window_*`, `lib_area_kb`,
  `psram_heap_kb`) remain only because the configuration schema is shared
  with the upstream build; configure still validates them but the runtime
  ignores them.

> **In plain English — why the PSRAM keys still exist.**
> The same CMake scripts and `os_config.json` structure are used by the
> upstream Waveshare board (which has 8 MB PSRAM). Keeping the keys means
> one schema and one configure validator serve both trees; on the Pico 2
> / WeAct profiles `PICO2_NO_PSRAM=1` simply makes the PSRAM code paths
> unused. Do not read `psram_heap_kb = 1024` as “1 MB of PSRAM exists” on
> these boards — there is no PSRAM chip, and `free` omits the PSRAM rows.
> On the upstream board, PSRAM had two hardware aliases of the same chip:
> cached `0x11000000` went through the 16 KB cache, uncached `0x15000000`
> bypassed it for DMA; neither exists on Pico 2.

# 2. Module A — TLB: the fast translation cache

## 2.1 What for / why

Every access to the 32 MB VRAM window traps in the MPU/PMP fault handler.
Without a cache, every trapped access would have to walk an L1 table, an L2
table and a PTE in SRAM to find the real 4 KB frame. The TLB is a small
software lookup table that remembers recent translations, so repeated
accesses to the same page only have to match a tag and jump to the frame.
A Soft-TLB hit is about **2.12 µs**; a full page-table walk is about
**4 µs** in the project docs. The code is ordinary C in `libtlb_smmu`;
there is no hardware TLB on the RP2350.

## 2.2 Where it is

| Piece | Source | Where it lives |
|---|---|---|
| Soft-TLB arrays and lookup/insert | `tlb_smmu/src/tlb_core.c`, `tlb_internal.h` | inside `tlb_g` in SRAM (~7.9 KB for all TLB/MMU state) |
| TLB shootdown / ASID flush | `tlb_shootdown_page_l`, `tlb_flush_*` in `tlb_core.c` | hot code copied to SRAM; arrays are in SRAM |
| Frame metadata and lending | `tlb_frame_meta_t`, `tlb_frames_lend`, `tlb_frames_return` | SRAM metadata; frames are in the shared `s_sram` arena |
| Page tables that the TLB caches | `tlb_core.c`, `tlb_vma.c` | 48 × 2 KB = 96 KB SRAM pool `g_l2_sram` |
| Page data | `tlb_core.c` backends | SRAM arena frames; dirty evictions to optional SD swap |

## 2.3 How it works

- **Geometry:** each core has **16 sets × 2 ways = 32 entries**.
- **Tag:** `((ASID << 16) | VPN)`; a hit also stores the PTE pointer, the
  4 KB SRAM frame pointer, owner ASID and protection.
- **Set index:** `set = (VPN ^ (VPN >> 4) ^ ASID) & 15`.
- **Context switches:** each process has a unique 16-bit ASID, so a
  thread switch does not flush the TLB; entries for other ASIDs simply do
  not match.
- **Hit:** the handler gets the frame pointer and emulates the access in
  the SRAM frame (about **2.12 µs** documented).
- **Miss:** the SMMU walks the page tables, brings the page into an SRAM
  frame (allocating/evicting/reading swap if needed), then inserts the
  entry.
- **Shootdown:** page-table mutations take RP2350 **SIO spinlock 31**
  and directly clear matching/tag entries in both cores' SRAM TLB arrays;
  no inter-processor interrupt (IPI) is needed. Global ASID-0 entries are
  found by scanning all sets.
- **Invalidation:** unmap/protect, Clock-LRU eviction and space destroy
  clear matching entries; destroying a space flushes its ASID.
- **Thread binding:** `rp2350_uos_smp*.cpp` maps each µOS++ thread to its
  `tlb_space_t`; `TLB_MAX_THREAD_BINDS` is
  `MAX_PROC_SLOTS × (2 + uos_threads_per_proc)` = 16 × 3 = **48** (`pico2`)
  or 16 × 4 = **64** (WeAct), configure cap 64.

> **In plain English — why a TLB needs ASIDs and shootdowns.**
> A **TLB** is a tiny “cheat sheet” mapping `(which process, which virtual
> page) → which SRAM frame`. The **ASID** is the process's name on that
> cheat sheet; otherwise two processes using the same virtual address
> could read each other's frame. A **shootdown** means “erase stale cheat
> sheet lines on both cores when a page moves or its permissions change”.
> Because both cores' cheat sheets are plain SRAM arrays, the core making
> the change can write zeros into the other list directly while holding
> a hardware spinlock — no IPI message is needed.

## 2.4 Dimensions, measurements and limits

| Item | Value |
|---|---:|
| Entries per core | 32 (16 sets × 2 ways) |
| Cores | 2 |
| Tag width | 16-bit ASID + 16-bit VPN |
| Maximum address-space descriptors (`TLB_MAX_SPACES`) | 16 |
| Processes default (`max_procs`) | 3 `pico2` / 5 WeAct |
| Thread-to-space binds (`TLB_MAX_THREAD_BINDS`) | 48 `pico2` / 64 WeAct (`MAX_PROC_SLOTS` 16 × (2 + `uos_threads_per_proc`); configure cap 64) |
| `TLB_MAX_FRAMES` compile cap | 512 metadata entries |
| Actual arena frames at boot | 56 / 48 (pico2 ARM/RV), 56 / 48 (WeAct ARM/RV) |
| TLB floor (`frames_min_kb`) | 64 KB = 16 frames |
| Pool maximum after floor | 160 / 128 KB (pico2 ARM/RV), 160 / 128 KB (WeAct ARM/RV) |
| Documented Soft-TLB hit / walk | ~2.12 µs / ~4 µs; no dedicated Pico 2 re-measurement recorded |
| Cross-core shootdown | Direct SRAM invalidation under SIO spinlock 31; no IPI |

# 3. Module B — SMMU: trap window, page tables, POSIX VM and swap

## 3.1 What for / why

“SMMU” here means the **software memory-management subsystem** inside
`libtlb_smmu`, not an Arm hardware System MMU. It gives the RP2350 what
the hardware lacks:

1. a **32 MB virtual address window** per process (`0x60000000`–
   `0x61FFFFFF`; the upstream PSRAM board had 256 MB; this port has 32 MB
   because the page tables must live in 96 KB of SRAM instead of 512 KB
   of PSRAM);
2. **isolation** between apps through separate page tables and ASIDs;
3. **demand paging** from zero pages, flash files/templates, or SD swap;
4. **copy-on-write** private pages from shared templates;
5. a **POSIX-like API** (`mmap`, `munmap`, `mprotect`, `msync`,
   `madvise`, `vmalloc`, `vfree`) and named shared memory;
6. a **fixed-VA window** used by SMMU-aliased globally shared libraries;
7. a **2-tier physical memory hierarchy** here: SRAM frames → optional
   microSD cold swap (no PSRAM tier).

> **In plain English — “virtual memory” (vmem) in one paragraph.**
> Programs use **virtual addresses** (`0x60000000` and up). Those are not
> real memory locations; they are page numbers in a per-process map. The
> OS keeps a table saying “virtual page N of process P is currently in
> SRAM frame F” or “is saved in SD swap slot S” or “has never been
> touched yet (return zeros)”. This lets every process see a large,
> isolated, contiguous address space, and lets the OS move 4 KB pages
> between SRAM and SD as needed. The price is that every access to this
> “fake” memory traps and is emulated in software. Real SRAM and Flash
> accesses outside the window do **not** trap and run at full speed.

## 3.2 Where it is

| Piece | Source file(s) | Notes |
|---|---|---|
| Core state, Soft-TLB, page tables, frame allocator, Clock-LRU, swap bitmap allocator | `tlb_smmu/src/tlb_core.c` | `tlb_g` ~7,940 B in SRAM |
| VMA list, `mmap`/`munmap`/`mprotect`/`vmalloc` | `tlb_smmu/src/tlb_vma.c` | L1/VMA/L2 tables from the SRAM table pool |
| Named POSIX shared memory | `tlb_smmu/src/tlb_shm.c` | 16-slot table in SRAM; data in frames/swap |
| Public headers | `tlb_smmu/include/tlb_smmu/tlb_smmu.h`, `posix.h`, `backend.h`, `port.h`, `uos_smp.h` | types, flags, limits |
| ARM trap entry / decoder | `tlb_fault_m33.S`, `tlb_emulate.c` | Thumb-2 / FPU / exclusive emulation |
| RISC-V trap decoder | `tlb_emulate_rv.c` | RV32I/C/A load/store/AMO emulation |
| Hardware trap setup | `tlb_mpu.c` (ARMv8-M MPU), `tlb_pmp_rv.c` (PMP) | installed on both cores |
| Platform port / initialization | `tlb_smmu/src/ports/rp2350_uos_smp.cpp`, `rp2350_uos_smp_rv.cpp` | no-PSRAM `g_l2_sram`, swap bitmap, SD backend, TLB init |
| Swap backend | `tlb_smmu/src/backends/backend_sdcard.cpp` | SPI0 microSD cold swap; optional |
| Flash writer | `tlb_smmu/src/ports/flash_rp2350.cpp` | SRAM-resident XIP-off writer |

## 3.3 How it works

### 3.3.1 Hardware trap

- **ARM root:** two overlapping ARMv8-M MPU regions cover the 32 MB VRAM
  window with `XN=1, AP=00`. A load, store, FPU access or exclusive
  access in the window raises a synchronous **MemManage** fault before
  reaching the bus.
- **RISC-V root:** a NAPOT PMP entry (not locked; `PMPCFGM0` applies it to M-mode
  too) marks the window No-Access; accesses raise load/store access faults (`mcause = 5` or 7).
- **Guests:** the supervisor sets the same trap window on Core 1. A guest
  VRAM access is decoded there and sent through the mailbox to the Core 0
  `guest-proxy`, which performs the translation/access against the
  guest's `tlb_space_t`.

> **In plain English — a trap is a controlled crash.**
> The MPU/PMP is told “any access to `0x60000000`–`0x61FFFFFF` is
> forbidden”. When the program touches that range, the CPU stops at that
> instruction and jumps to the OS fault handler instead of really
> accessing memory. The handler looks at the instruction, does the work
> itself (read/write the real SRAM frame), skips the instruction, and
> resumes. From the program's point of view it is normal memory; only the
> timing (about 2 µs) reveals the trick.

### 3.3.2 Fault path in order

1. Trap entry saves registers (and FPU registers if needed) and calls the
   dispatch routine.
2. The instruction is decoded: virtual address, size, read/write,
   registers, PC; the current thread's `tlb_space_t` (ASID) is found.
3. The TLB is checked. A hit gives the SRAM frame pointer; emulate the
   instruction, advance PC and return.
4. On a miss, the handler walks **L1 → L2** page tables. The L1 table,
   VMA table and L2 table all come as 2 KB slots from the shared **48-table
   SRAM pool** (`g_l2_sram`), allocated lazily on demand.
5. If the PTE is `SWAPPED`, the page is read back from SD swap into a
   free/lent SRAM frame. If it is `ANON`, zero it. If it is `DIRECT`/`COW`,
   copy from the direct source (flash template, `.vram_data`, or file) and
   mark CoW. A write to a private read-only/direct page turns it into a
   private anonymous page.
6. If no frame is free, **Clock-LRU** sweeps reference bits; a dirty victim
   is written to an SD swap slot; a clean direct page is simply dropped.
7. The handler installs the TLB entry, performs the access in the SRAM
   frame, advances PC and returns. Unaligned cross-page accesses split into
   two page operations.

> **In plain English — what a page-table walk does.**
> The handler needs to translate one virtual page number into an SRAM
> frame. It first looks in the process's **L1 table** (256 pointers, one
> per 1 MB region) for the right 1 MB chunk; that entry points to an **L2
> table** (256 8-byte PTEs, covering 1 MB, 4 KB pages). The PTE says
> whether the page is present in SRAM (`frame`), swapped out (`SWAPPED` +
> slot number), or just a template. Creating L2/L1/VMA tables on first
> use avoids reserving tables for untouched address ranges. All these
> tables are 2 KB slots allocated from the single 48-slot SRAM pool, so
> the total table memory is fixed at 96 KB.

### 3.3.3 Page-table geometry and address-space regions

```text
32-bit VA: [31:28] 0x6 | [27:25] 0 | [24:20] L1 | [19:12] L2 | [11:0] offset
VPN = (VA - 0x60000000) >> 12   (13 bits = 8,192 pages = 32 MB)
L1  = VPN >> 8   (0..31 used in the 32 MB window; 256-entry L1 table)
L2  = VPN & 0xFF (0..255; one 4 KB page per PTE)
```

| Virtual range | Size | Role |
|---|---:|---|
| `0x60000000`–`0x61AFFFFF` | 27 MB | Automatic per-process virtual range (`mmap`, `vmalloc`, `.vram_bss`) |
| `0x61B00000`–`0x61EFFFFF` | 4 MB | Fixed-VA shared-library data window (`TLB_LIB_FIXED_BASE/SIZE`, `TLB_MAP_LIB`); page `0x61B00000` is each process's `__unix_sys` word; library data starts at `0x61B01000` |
| `0x61F00000`–`0x61FFFFFF` | 1 MB | Global named shared memory (ASID 0, visible to all processes/ISAs) |
| **Total** | **32 MB** | One VRAM trap window |

- **L1 table:** 256 entries; each entry is a 4-byte L2 pointer plus a
  2-byte valid count = **1.5 KB payload** in one 2 KB table slot. Only
  the first 32 L1 entries are reachable in the 32 MB window. Allocated on
  the first page-table entry of a space, not stored inside the process
  table entry.
- **L2 table:** 2 KB = 256 × 8-byte PTEs; each covers 1 MB. Pool has 48
  such 2 KB tables (96 KB), shared by L2 tables and L1/VMA tables.
- **VMA table:** another 2 KB table, holding up to **85 VMAs** per address
  space (`TLB_MAX_VMAS` = 2048 / 24 bytes per VMA). Allocated at the
  space's first mapping; lookup scans only up to the highest used index.
- **Space descriptor:** `tlb_space_t` is 20 bytes in the process table:
  two pointers (`l1t`, `vmas`), ASID, flags, name pointer and bump hint.
  A space that never maps VRAM holds no tables.
- **PTE fields (8 bytes):** flags `VALID`, `PRESENT`, `READ`, `WRITE`,
  `DIRTY`, `ACCESSED`, `SWAPPED`, `COW`; `src_kind` (`ANON`, `DIRECT`,
  `BACKEND`); `frame` index into the arena when present; `backing` = swap
  slot when swapped or backend offset.
- **Maximum address spaces:** `TLB_MAX_SPACES = 16`; practical limit is
  also bounded by the 48-table pool (`max_procs` 3/5 plus kernel/global
  space; each space needs 1 L1 + 1 VMA table plus L2 tables for touched
  1 MB regions).
- **Auto-VA rules:** `find_free_va_l` skips both the 4 MB fixed shared
  library window and the top 1 MB SHM; `tlb_mmap_in` rejects any mapping
  overlapping the fixed window unless `TLB_MAP_LIB` is set, so an app's
  `MAP_FIXED` cannot alias it. Auto `mmap` gets 27 MB.
- **Named SHM rules:** the top 1 MB `0x61F00000`–`0x61FFFFFF` is
  reserved for global ASID-0 SHM; up to 16 segments, names < 24 chars,
  each with a trailing 4 KB guard page; segments are allocated inside the
  1 MB region.

> **In plain English — why the L1 table has 256 entries but only 32 are
> used.**
> The L1/L2 design is generic for up to 256 MB (256 × 1 MB). On the
> no-PSRAM profiles the configured window is only 32 MB, so VPN has 13
> bits and only L1 indices 0..31 are ever addressed. The table still has
> 256 slots because the code and `tlb_l1_t` layout are shared with the
> upstream 256 MB build; the unused 224 entries are just zeroed memory in
> the table that is not used. Some older docs call this a “1 KB / 253
> entry L1 inside the process entry”; the code actually allocates a 1.5 KB
> payload (256 pointers + 256 counters) in a 2 KB slot from the SRAM pool
> on first use. `TLB_MAX_VMAS` is **85**, not 32.

### 3.3.4 Mapping sources and copy-on-write

| Source kind | Meaning | On write | On eviction |
|---|---|---|---|
| `ANON` | Demand-zero anonymous memory | normal writable page | dirty page → SD swap |
| `DIRECT` | Direct flash/ROM/`.vram_data`/file pointer | first write makes private CoW copy, then behaves as anonymous | clean page dropped; dirty CoW page goes to swap |
| `BACKEND` | Block-device/backend-backed shared mapping | writes sync back via `msync`/eviction | written to its backend |

`tlb_read` / `tlb_write` and app helpers `sys_vread` / `sys_vwrite` access
a block through the explicit fault path once instead of trapping per
element; guests use `VREAD`/`VWRITE` mailbox RPCs for bulk copies.

> **In plain English — copy-on-write and why it saves memory.**
> A read-only file mapping or a shared-library data template lives in
> Flash (or one shared page). On first access it is copied into an SRAM
> frame as a clean page. As long as the program only reads it, many
> processes could share the same read-only source page. The first write
> needs a private, modified copy, so the handler duplicates the page into
> a private frame and marks it writable (`DIRTY`), and from then on it
> behaves like ordinary anonymous memory. That is **copy-on-write**:
> “share until someone writes; then copy just for that writer”. It is what
> lets fixed-VA shared libraries share one code/data template but give
> each process fresh writable state.

### 3.3.5 The 2-tier memory hierarchy and swap (no PSRAM)

| Tier | Physical medium | Capacity / geometry | Notes |
|---|---|---|---|
| 1 (hot) | SRAM arena frames | pico2: 56 ARM / 48 RV; WeAct: 56 ARM / 48 RV frames when pool is empty; floor 64 KB = 16 frames; pool max 160/128/160/128 KB | live VRAM pages; Clock-LRU eviction |
| 2 (cold) | microSD raw Partition 2, SPI0 12 MHz | optional 1 GB nominal; backend `swap_sz = partition - 256 KB`; max tracked 262,144 slots; a 1,024 MiB partition gives 262,080 slots | dirty pages written in 4 KB chunks (8 sectors); no PSRAM fast tier |

- **Active swap mode:** `UNIX_SWAP_KIND` defaults to `TLB_SWAP_TIERED`.
  On `PICO2_NO_PSRAM` builds `tlb_uos_smp_init()` sees `g_psram_ok = false`;
  if SD Partition 2 exists it uses the ordinary SD backend as the single
  swap backend (`g_tiered_active = false`), and if Partition 2 is absent
  it leaves `tc.swap` unset (no swap; only resident SRAM frames). There is
  no PSRAM fast-slot range; `TLB_SWAP_PSRAM` returns an error because
  `g_psram_ok` is false.
- **Bitmap:** `g_swap_bitmap[TLB_MAX_SWAP_SLOTS / 32]` = 8,192 words =
  **32 KB static SRAM** in both ports. `tlb_init()` zeroes it; `tlb_sd_init`
  finds Partition 2 in the MBR; `tlb_sd_clean_swap()` zeros first and last
  64 KB of the partition at boot. `swap_alloc_l()` uses a circular rover
  over all slots; `swap_free_l()` clears a bit. PTE `backing` holds the slot
  index; `free` reports `max_swap_slots`, used KB, free MiB and read/write
  counts.
- **Frames vs pool:** the same 4 KB pages in `s_sram` are sometimes TLB
  frames and sometimes process heap/stack blocks. `blk_alloc`/
  `proc_take_sram` lend frames from the TLB (`tlb_frames_lend`) and evict
  any page under them first; `blk_free`/`blk_shrink` return frames. The TLB
  always keeps `frames_min_kb` (64 KB / 16 frames).
- **Clock-LRU:** frames have accessed/reference bits; when no free frame
  exists, the clock sweeps the arena's metadata entries (up to 56/48/46),
  giving recently used pages a second chance; dirty victims are written to
  swap, clean direct pages dropped, and the victim's Soft-TLB entries are
  invalidated on both cores under spinlock 31.
- **Swap example:** if a working set exceeds the arena frames, older dirty
  pages go to Partition 2; reading them later may evict another dirty page
  in turn. Because SPI0 at 12 MHz is much slower than SRAM, large working
  sets (for example `mat-arm.elf` 6.4 MB or `mat-riscv.elf` 4.0 MB) spend
  most of their time in swap if Partition 2 exists; without Partition 2
  only the resident frames hold pages and such workloads may fail or run
  with much smaller effective memory.

> **In plain English — “swap page”, “page in/out”, “bitmap” again.**
> A **swap page** is a saved 4 KB copy of a dirty VRAM page. “Swap out”
> means copy SRAM frame → SD slot and mark the PTE `SWAPPED`; “swap in”
> means copy SD slot → SRAM frame and clear the swap bit. Only dirty pages
> need saving; a clean copy of a Flash file can simply be thrown away and
> re-read later. The **swap bitmap** does not store page contents; it only
> remembers which SD slots are free or taken (1 bit per 4 KB slot). At boot
> the whole bitmap is cleared because the contents of the raw partition are
> not trusted across a reset. The 32 KB bitmap itself always sits in SRAM
> in this no-PSRAM port.

### 3.3.6 POSIX VM API and named shared memory

- `mmap` / `munmap` / `mprotect` / `msync` / `madvise`; `vmalloc`/`vfree`
  return demand-zero virtual memory with a trailing 4 KB guard page
  (`tlb_vmalloc` per process, `tlb_vmalloc_global` in global space).
- `tlb_shm_open` gives a named segment in the global ASID-0 1 MB region
  `0x61F00000`–`0x61FFFFFF`: up to **16 segments**, names < 24 chars, each
  with a trailing 4 KB guard page. All processes, threads and both ISAs
  see the same VA → the same physical frames; ARM `LDREX/STREX` and RISC-V
  `LR/SC/AMO` are emulated coherently under SIO spinlock 31.
- Linker attributes `TLB_VRAM_BSS` (`.vram_bss`, NOLOAD) and
  `TLB_VRAM_DATA` (`.vram_data`, initial image in Flash, CoW on first
  touch) let programs place large arrays in VRAM without spending SRAM or
  Flash on zeros. In this lean build `g_kbuf_vram` is 1 MB and `vtest`
  tests 1 MB `new[]` + 1 MB `.vram_bss`.
- The µOS++ hybrid `pmr` resource sends kernel allocations `< 8 KB` to the
  SRAM heap and `>= 8 KB` to `tlb_vmalloc_global()` (VRAM + guard page).
  App allocations go through the per-process heap instead.

> **In plain English — shared memory vs shared library data.**
> Named **SHM** (`shm_open`, `shm`, `ipc0`) is *truly shared memory*: one
> block of physical pages mapped at the same virtual address in several
> processes; if process A writes, process B sees it. It is the IPC mailbox
> between apps and between ARM and RISC-V coders. The **fixed-VA library
> data window** is different: all processes use the same *virtual address*
> (so one compiled copy of a non-PIC library works everywhere), but each
> process has its own **private copy-on-write** physical pages, so a write
> in A does not change B's variable. Code and initial data templates are
> shared in Flash; writable state is per-process.

### 3.3.7 Fixed-VA shared libraries: SMMU-aliased data

This is the implemented answer for self-contained `.unix_share` libraries
that want one flash code copy for all processes without a PIC/GOT ABI:

1. A library source file carries a non-empty `.unix_share` section marker.
   The loader marks a unit for the global path only when all its members
   are marked and every imported unit is also fixed-VA.
2. `unit_get()` links it once per ISA as **`FK_LIBSHARE`**: code, sorted
   unwind table, export table and a page-aligned initial data template go
   into one flash extent. Code is streamed by SCL patch 0007; code runs
   XIP at its flash address.
3. `share_va` is allocated page-aligned from `0x61B01000` upward inside
   the 4 MB window `0x61B00000`–`0x61EFFFFF`, avoiding every live
   `FK_LIBSHARE` unit. Page `0x61B00000` is each process's private
   `__unix_sys` API word.
4. At launch, `share_map_process()` maps each unit's `share_va` range with
   `TLB_MAP_FIXED | TLB_MAP_PRIVATE | TLB_MAP_DIRECT | TLB_MAP_LIB` from
   the flash template and maps the `__unix_sys` page `ANON`; it patches
   `__unix_sys` with `tlb_write` (OS table for native, supervisor table
   for guest).
5. Every process gets private CoW pages on first write. ARM `.ARM.exidx`
   registration is refcounted across processes; `tlb_space_destroy`
   releases fixed-VA pages/swap/VMAs at process exit. A `FK_LIBSHARE`
   entry stays pinned while any live process maps it.
6. **Cost:** every read/write of a library global traps (~2.1 µs native
   hit, plus page faults/swap; guest accesses add a mailbox RPC). Use it
   for cold or state-light libraries, not libc/libm/`printf`/`malloc` or
   C++ exception-heavy hot state.

Test fixtures carrying `.unix_share`: `shc` (C mutable state, `s_base = 7`,
`shc_bump`, `shc_sum`, `shc_addr`) and `cppsh` (C++ constructor/vtable/
`new`); `shx` checks fixed address and per-process state; `sb`/`cb` combine
ordinary libraries with fixed-VA `shc`.

> **In plain English — why a library global becomes slow.**
> Ordinary code/data in Flash/SRAM runs normally. But a `.unix_share`
> library's mutable variables intentionally live at a **fixed VRAM
> address** (the same number in every process). Because that address is
> inside the trapped VRAM window, every read or write of a variable goes
> through the SMMU trap handler, which finds the current process's private
> CoW page. That is why library *code/read-only data* can be shared freely
> and run at Flash speed, while *writable globals* are cheap only if the
> library touches them rarely. This trick needs no compiler PIC/GOT
> changes: the compiler already generated absolute addresses for a fixed
> virtual address. The tradeoff is deliberate opt-in.

## 3.4 SMMU placement on the three media

| Medium | What the SMMU/TLB subsystem keeps there |
|---|---|
| **Flash** | `libtlb_smmu` code/rodata (hot trap/Soft-TLB/emulation code copied to SRAM); `.vram_data` initial images; `FK_LIBSHARE` code + initial data templates |
| **SRAM** | `tlb_g` ~7.9 KB, page-table pool `g_l2_sram` 96 KB, swap bitmap 32 KB, live 4 KB VRAM frames in `s_sram` arena, `s_shm` table, guest supervisor trap code/stack |
| **microSD** | cold-swap pages on Partition 2; FAT32 files read/mapped via `DIRECT`/`BACKEND`, with live copies in SRAM frames |

## 3.5 SMMU dimensions, measurements and limits

| Item | Value / limit (`pico2` / WeAct unless stated) |
|---|---|
| Virtual window | **32 MB** `0x60000000`–`0x61FFFFFF` |
| Page size | 4 KB |
| Pages in window | 8,192 (VPN 13 bits) |
| Address-space descriptors | 16 (`TLB_MAX_SPACES`) |
| L1 table | 256 entries, 1.5 KB payload in a 2 KB SRAM table; 32 entries used by the 32 MB window; allocated on first page-table entry |
| L2 table | 256 × 8 B = 2 KB, covers 1 MB |
| L2/L1/VMA table pool | 48 × 2 KB = **96 KB SRAM** (`g_l2_sram`); 32 tables cover a full 32 MB space, the rest hold L1/VMA tables |
| VMAs per space | **85** (one 2 KB table, `TLB_MAX_VMAS`) |
| Fixed-VA library window | **4 MB** `0x61B00000`–`0x61EFFFFF`; `0x61B00000` = `__unix_sys`, data from `0x61B01000` |
| Automatic `mmap` range | **27 MB** (32 − 4 − 1 MB) |
| Named SHM | 1 MB global region, **16** segments, names < 24 chars, trailing 4 KB guard per segment |
| Swap slots maximum | 262,144 × 4 KB = **1 GB** tracked by the 32 KB SRAM bitmap; optional SD Partition 2 only; 1,024 MiB partition → 262,080 backend slots |
| Native frame array cap | `TLB_MAX_FRAMES = 512` metadata entries; actual arena 56/48 (pico2), 56/48 (WeAct) frames |
| TLB floor | 64 KB = 16 frames |
| Documented hit / walk | ~2.12 µs / ~4 µs; no dedicated Pico 2 timing benchmark recorded |
| Code execution from VRAM | **forbidden**: MPU XN / PMP no-X; the handler only handles data accesses |
| App isolation | **VRAM is isolated by ASID**; apps run privileged and can access other SRAM (and, on upstream, PSRAM), except native apps started with `exec -u` (user mode) |

# 4. Module C — the Linux-like OS layer (RP2350-UnixMixt)

## 4.1 What for / why

A bare RTOS offers threads and mutexes, not a Unix user experience. This
layer turns µOS++ IIIe SMP + `libtlb_smmu` + SCL into a small Unix-like
multi-process OS:

- a prompt and interactive shell (`rp2350-arm:/#` or `rp2350-riscv:/#`),
- processes (`exec`, `spawn`, `ps`, `kill`, `wait`) with arguments and
  exit status,
- a FAT32 filesystem on the SD card and a flash app store/cache,
- per-app virtual terminals multiplexed over one UART,
- POSIX-style memory, shared-memory IPC and file access through a
  30-entry syscall table,
- dynamic loading of apps and libraries at run time,
- two root ISAs in one source, with transparent guest execution on Core 1.

It is “Linux-like” in interfaces and concepts, not a Linux kernel: there
is no hardware MMU, no fork/execve binary compatibility, no Linux syscall
ABI, and privilege isolation in SRAM only for native apps in user mode
(`exec -u`).

## 4.2 Where it is

| Piece | File(s) | Role |
|---|---|---|
| OS core, shell, process manager, allocators, flash store, cache, runtime | `tests/rp2350-unix-lite/main.cpp` (~12,728 lines) | Everything around µOS++ and SCL |
| FAT32 driver | `tests/rp2350-unix-lite/fat32.cpp` / `.h` | MBR Partition 1, long names, random access with one-sector cache, synchronous sector API |
| App C library | `tests/rp2350-unix-lite/libunix/` (`crt0.c`, `stdio.c`, `string.c`, `sys.c`, `unix.h`) | `main(argc, argv)`, `printf`, string functions, `mmap`, `sys_*` wrappers |
| App ABI | `tests/rp2350-unix-lite/unix_abi.h` | 30-entry `unix_api_t`, `UNIX_APP_NEEDS`, flags, `unix_args_t` |
| Guest supervisors | `tests/rp2350-unix-lite/rv_sup/` and `tests/rp2350-unix-mixt/arm_sup/` | Run guest tasks on Core 1, decode traps, forward RPC, run guest constructors/C++ runtime |
| Shared mailbox | `tests/rp2350-unix-mixt/shared/guest_bridge.h`, `tests/rp2350-unix-lite/rv_sup/rv_bridge.h` | 1 KB mailbox at `0x2007F000`, 116 B per task slot, `lib_hdr_t` 524 B (528 rounded to 8) |
| Build configuration | `CMakeLists.txt`, `CMakePresets.json`, `cmake/*.cmake`, `os_config*.json` | four presets/profiles, validated constants, seed embedding, board/toolchains |
| Host tools | `shell.sh`, `scripts/clone-deps.sh`, `scripts/format-sdcard.sh`, `tests/rp2350-unix-mixt/{mux.py,term.py,xfer.py,test-shell.py}` | build/flash/attach, dependency clone, SD format, serial mux/transfer/tests |
| Tests | `tests/rp2350-unix-mixt/host/`, `test-shell.py`, `mux.py` | host portability gate + board test suites |

## 4.3 How it works

### 4.3.1 Boot / root selection and lean boot

1. RP2350 boot ROM reads `IMAGE_DEF` at Flash `0x10000000`: it selects
   Cortex-M33 on both sockets for the ARM root or Hazard3 RV32 on both
   sockets for the RISC-V root. The RISC-V image also includes the
   fixed `.data.amo`/`.bss.amo` startup fix needed on no-PSRAM boots.
2. Clocks, UART0 (GPIO0/1), LED (GPIO25) and DWT are initialised. Under
   `PICO2_NO_PSRAM=1`, the constructor skips PSRAM/QMI discovery/tuning
   entirely (`g_psram_ok = false`); the free store is set up from
   `_Heap_Begin.._Heap_Limit`.
3. `tlb_uos_smp_init()` configures the virtual window (32 MB), the SRAM
   L2 pool (`g_l2_sram`, 48 tables), the shared arena, optional SD swap
   and the 32 KB swap bitmap, installs the MPU/PMP trap window, and
   starts/joins Core 1. On the ARM root `tlb_uos_smp_launch_core1()` runs
   before `tlb_uos_smp_init()`; on the RISC-V root the order is reversed
   (`init` then launch Core 1) — the code has retained that ordering from
   the upstream board, although both roots now execute the main kernel
   from Flash XIP and there is no PSRAM to tune.
4. `flash_identify()` reads the JEDEC ID; `flash_store_init(true)` loads
   and validates the app-store directory, drops stale-format entries and
   reserves cached apps' SRAM cache-globals blocks. FAT32 Partition 1 is
   mounted (failure is fatal); Partition 2 is detected optionally.
5. The embedded seed files (default 64, or `APPS`/`EXTRA_APPS` selection)
   are written from flash seed arrays onto the FAT32 card at every boot,
   along with `README.TXT`.
6. In the `PICO2_NO_PSRAM` lean boot, the full upstream PSRAM/flash
   self-test is compiled out: after printing the compact status block it
   runs a short self-test (`bigcpp_selftest`, `exec_l_selftest`) and prints
   `RESULT:` (with `--all` and the test apps: 219 pass on ARM and on RISC-V); then interactive
   builds (`INTERACTIVE_SHELL=ON`, the preset default) enter the shell;
   non-interactive builds exit.
   The guest supervisor (`rv_sup` + `rv_sup_xip` on ARM root, or
   `arm_sup` on RISC-V root) is embedded in the image and copied into
   SRAM when needed.

> **In plain English — boot in one pass.**
> Power on → boot ROM starts the root ISA → the OS sets up clocks, UART,
> SD and the software MMU → it mounts the FAT32 card and copies the seed
> apps/libs onto it → it prints a short banner/status → the shell prompt
> appears. The “lean” no-PSRAM boot skips the long PSRAM tuning and
> full self-test that the upstream board did; there is no PSRAM chip to
> probe. The guest supervisor (the tiny program that lets Core 1 run apps
> of the other ISA) is already embedded in the firmware, not loaded from
> SD.

### 4.3.2 Two roots, one source

`main.cpp` compiles for either ISA (`__riscv` sets `ROOT_RV = 1`). The
differences are a small set of names and a few startup/launch details:

| Property | ARM root | RISC-V root |
|---|---|---|
| Kernel cores | 2 × Cortex-M33 | 2 × Hazard3 RV32 |
| `ARCHSEL` normal | `0x0` (Arm + Arm) | `0x3` (RV + RV) |
| `ARCHSEL` with guest | `0x2` (Core 1 = RISC-V) | `0x1` (Core 1 = Arm) |
| Guest supervisor | `rv_sup.bin` **6,140 B** at `0x2007C000` (8 KB slot); its C++ runtime `rv_sup_xip.bin` **38,320 B** at `0x102F0000` (64 KB slot) | `arm_sup.bin` **20,224 B** (`pico2`) / **20,228 B** (WeAct) at `0x2007A000` (20 KB slot); includes C++ runtime |
| Kernel code placement | `.text`/rodata **Flash XIP**; `.data`, hot `libtlb_smmu` code, SRAM flash writer, `.psram_ram` if any copied to SRAM | same pattern (Flash XIP; hot MMU code/data and `.data.amo` in SRAM) |
| Native apps | `*-arm.elf` | `*-riscv.elf` |
| Guest apps | `*-riscv.elf` | `*-arm.elf` |
| C++ runtime for apps | in kernel for native; `rv_sup`+`rv_sup_xip` for RISC-V guests | in kernel for native; `arm_sup` for ARM guests |

**Important correction to some older prose:** both current CMake roots
execute the main kernel from Flash XIP; only the hot `libtlb_smmu`/trap
code, `.psram_ram` (if compiled), the flash writer and small hot data are
copied to SRAM. On this no-PSRAM port `.psram_ram` is compiled out and
the RISC-V AMO lock words are folded into normal `.data`/`.bss`; the
kernel does not run entirely from SRAM on ARM.

### 4.3.3 Core 1 ISA hot-switch (native ↔ guest)

When the first guest app starts:

1. `cpu_online(1, false)` takes Core 1 offline; Core 1 returns to its idle
   loop and native threads remain unpinned (`AFF=0+1`).
2. Core 0 waits until Core 1 is idle, copies the supervisor binary into
   its SRAM slot (`0x2007C000` or `0x2007A000`), clears the mailbox at
   `0x2007F000`, writes `ARCHSEL` and resets Core 1 into the guest ISA
   through the PSRM/PSM and SIO boot-ROM launch sequence.
3. Core 1 boots `rv_sup` or `arm_sup`, signals `RV32`/`ARM3` magic into
   the mailbox, and serves guest task slots from Core 0's `guest-proxy`
   thread.
4. Every guest syscall or VRAM access goes through the single mailbox:
   `guest-proxy` executes it on Core 0 against the guest process's space
   and returns the result. Max burst is 16 requests before Core 0 lets
   other threads run.
5. When the last guest exits or is killed, Core 0 asks the supervisor to
   halt, switches `ARCHSEL` back to the native ISA, relaunches Core 1 as a
   native secondary core, reinstalls the trap window/MPU/PMP and brings it
   online again.

Guest limits are structural: guests are cooperative (yield/sleep/blocking
I/O), have one thread, all share Core 1, and each VRAM trap is a cross-core
mailbox round trip (use `sys_vread`/`sys_vwrite` for bulk data).

> **In plain English — guest, supervisor, mailbox, RPC.**
> A **guest** app is compiled for the ISA that is *not* the root. The OS
> cannot run it directly on Core 0 while maintaining the root kernel, so
> Core 1 is temporarily repurposed: it is reset into the guest ISA and
> runs a tiny **supervisor** (`rv_sup` or `arm_sup`) plus the guest app.
> The supervisor cannot call root OS functions directly, so it writes
> requests/values into a shared **1 KB mailbox** in SRAM and rings a
> signal; Core 0's **guest-proxy** thread reads the mailbox, performs the
> syscall or VRAM operation, writes the answer back, and Core 1 continues.
> That request/response call is an **RPC** (remote procedure call). It is
> slow compared with a direct call, which is why guests should use bulk
> `vread`/`vwrite` and avoid tight `printf` loops.

### 4.3.4 µOS++ SMP kernel glue

- µOS++ IIIe SMP provides the preemptive scheduler, thread objects,
  mutexes, clocks and memory resources; both cores share one ready list.
- Nine changes made for this project (`patches/micro-os-plus-iii/`; the first six
  are in µOS++ since 31 December 2026, their files in `merged/`) add CPU hot-plug
  (`cpu_online`), wake placement to an idle allowed core, PSRAM reset
  fixes (volatile loops, RX FIFO drain, multicore guard), a mutex
  pre-scheduler fix, hooks at a context switch to end a faulty app, Core 1's `mscratch` at start (RISC-V), and weak C++ exception globals. More, in
  `patches/micro-os-plus-iii-riscv/`, let apps run in U-mode. The PSRAM fixes remain in the kernel clone even
  though PSRAM init is compiled out on these builds.
- Native app/worker threads get a one-shot placement hint for an idle
  online core, then are restored to `AFF=0+1`; threads remain unpinned.
  Wake placement: Core 0 runs the clock and wake events; if another
  allowed core is idle it sends an IPI so that core takes the thread.

### 4.3.5 Process model and memory ownership

- The process table `s_procs` holds 16 pointers (64 B); a process's
  descriptor is taken from the SRAM pool on admission (at most
  `max_procs` = 3 on `pico2`, 5 on WeAct). Each descriptor is **936 B ARM / 912 B RISC-V** on `pico2`, and
  **960 B ARM / 912 B RISC-V** on WeAct (the larger ARM entry has slots
  for `uos_threads_per_proc = 2`). It is bookkeeping, not a fixed memory
  partition. `tlb_space_t` (20 B) holds only pointers, the ASID and hints; L1/VMA/L2 tables
  live in the 48-table SRAM pool when needed.
- A process's memory is assembled from several places:
  - **Cached path (normal):** code and ordinary libraries live in a flash
    `FK_APP` extent and run XIP; the app's writable globals, its
    `lib_hdr_t` and any linked library globals live in a reserved block
    of the **24 KB SRAM cache-globals region**; the **heap** is one block
    (`p->blk`) and the **main stack** is a separate block
    (`p->stack_blk`) allocated from the shared SRAM pool; a second-thread
    stack is another pool block while that thread exists.
  - **Fixed-VA `.unix_share` data:** private CoW VRAM pages at fixed VAs
    in `0x61B00000`–`0x61EFFFFF`; code stays in a global `FK_LIBSHARE`
    flash extent.
  - **Large buffers:** VRAM via `mmap`, `sys_vmalloc`, `.vram_bss`, or
    C++ `new[]` ≥ 8 KB (hybrid allocator routes kernel `pmr` allocations
    to global VRAM).
- **Default needs:** `pico2` 8 KB main stack / 4 KB heap / 2 KB
  second-thread stack; WeAct 12 / 6 / 3 KB. `UNIX_APP_NEEDS` overrides
  stack/heap/thread_stack (each rounded up to 32 B; stacks capped at
  64 KB; heap capped at the pool size). Arguments are capped at 8 words /
  128 string bytes.
- **Threads:** an ARM-root native app has `2 + uos_threads_per_proc` slots
  (main + one `thread_create` extra + 1 or 2 µOS++ API threads whose
  stacks come from the app heap); a RISC-V-root native app has 2 slots
  (main + one `thread_create`); a guest has one active task (the slot
  table has 2 and `thread_create` returns -1).
- **Heap growth:** native apps grow by up to **7** extra regions from the
  SRAM pool (8, 16, 32 KB ...; no PSRAM heap on this port), returned when
  entirely free; guest heaps grow up to **4** extra regions via
  `RV_RPC_HEAP_GROW` from Core 0, from the same SRAM pool. `memstat`
  records per-app stack/heap high-water marks in RAM and gives learned
  sizes on the next run (killed runs learn with a larger margin; no
  persistence across reboot).
- **Exit/kill:** destructors/atexit run in reverse, leftover threads stop,
  TLB space and pool blocks are freed, and the slot is reaped. A cached
  flash entry and its reserved 24 KB SRAM globals block **stay** for reuse
  until evicted/dropped.

> **In plain English — process memory in one picture.**
> Think of a running cached app as four pieces: (1) executable code and
> read-only data in Flash (shared persistent cache extent); (2) writable
> variables (`globals`/`.data`/`.bss`) in a small reserved block of the
> 24 KB SRAM cache region; (3) a heap block in the SRAM pool for
> `malloc`/`new`; (4) a separate stack block in the SRAM pool for
> function calls. The heap and stack are deliberately separate so a
> fragmented pool can still fit a 2 KB stack beside a 4 KB heap. Code
> never sits in SRAM. A fixed-VA shared library's code is in Flash, but its mutable
> variables appear at the same VRAM address in every process and get
> their own private page only when written.

### 4.3.6 Files, shell, terminals, syscalls

- **FAT32:** MBR Partition 1; long names up to 63 characters; root
  directory operations; one 512-byte sector cache; file transfer `rx`/`tx`
  uses the largest free SRAM pool block; `--push` limit is **128 KB**
  on both boards, the smaller root's configured pool;
  the board's actual free block may be smaller.
- **Shell commands:** `help`, `uname`, `arch`, `ls`, `cat`, `write`, `rm`,
  `echo`, `rx`, `tx`, `exec`, `spawn`, `ps`, `kill`, `wait`, `shm`,
  `flash` (`ls`/`rm`/`clear`/`put`/`test`/`check`/`stress`/`pctest`/
  `evtest`; `flash put` disabled on `pico2`), `lib` (`ls`/`rm`), `free`,
  `memstat`, `bench`, `sdbench`, `vtest`, `mux on|off`, `exit`.
- **Terminals:** one UART0 line at 115200 8N1; shell channel 0 plus up to
  8 dynamic app channels `1..8`; mux mode frames data with ASCII RS
  (`0x1E`) / US (`0x1F`), output frames up to ~300 bytes, per-process
  64-byte input rings; an app gets a channel only when it first prints or
  reads input. `mux.py` drives split-screen/PTY windows; `term.py` is the
  plain terminal; `xfer.py` handles push/pull.
- **Syscall table:** 30 entries: output/debug, `mmap`, `munmap`,
  `mprotect`, `vmalloc`, `vfree`, `getpid`, `getcpu`, `getasid`, `cycles`,
  file `write_file`/`read_file`, `yield`, `thread_create`/`join`,
  `sleep_ms`, `should_stop`, `shm_open/close/unlink`, `getc`,
  `getc_nonblock`, `atomic_add`, `vread`/`vwrite`, `flash_map`,
  `flash_mmap`, `flash_mmap_rw`.
- **Shared memory IPC:** 1 MB global region at `0x61F00000`; up to 16
  named segments; works across native/guest and ARM/RISC-V with coherent
  emulated atomics.
- **C/C++ runtime:** per-slot heap, `new`/`delete`, function-local static
  guards, constructors/destructors, `atexit` dynamic list nodes from the
  process heap, exceptions and RTTI for both ISAs. Native runtime is in
  the OS; guest runtime is in `rv_sup`/`arm_sup`. ARM uses sorted
  `.ARM.exidx`; RISC-V uses DWARF `.eh_frame` registered per module.
  Newlib-nano is available as libraries `libc-arm.lib` / `libc-riscv.lib`.
  Apps can import the ARM-root µOS++ API (`uosapi`).
- **Flash app store:** see SCL section below; OS owns directory, cache
  keys, eviction, flash writer, data-file commands and persistence.

> **In plain English — `exec`, process, thread and guest.**
> A **process** here is one loaded app slot (one `exec` call). A
> **thread** is an execution context inside that process sharing its
> memory; μOS++ schedules native threads on both cores. A **guest**
> process is an app of the other ISA with only one task on Core 1.
> `exec APP.elf` does not “run a file” in the Linux sense; it opens the
> file on SD, links it, places its memory, creates its address space and
> starts its entry. `ps` lists slots, `kill` asks apps to stop, `wait`
> reaps them. The shell and terminal windows are just UART text channels;
> talking to an app's terminal is not related to CPU count.

## 4.4 OS layer placement on the three media

| Medium | What the Linux-like OS layer puts there |
|---|---|
| **Flash** | Kernel text/rodata/vectors/`IMAGE_DEF` and embedded seed arrays (XIP); `rv_sup_xip` at `0x102F0000`; app store directory/extents (cached apps, `.lib` copies, shared units, WeAct data files); flash-writer scratch sector |
| **SRAM** | Kernel `.data`/hot MMU code, `.bss`, process table, `s_sram` arena/pool, OS heap/stacks, supervisors and mailbox, TLB/SHM tables, page-table pool, swap bitmap, 24 KB cache globals, loader/scan/cache state |
| **microSD** | FAT32 apps, libraries, user/data source files; optional 1 GB raw cold-swap Partition 2 |

## 4.5 OS dimensions, measurements and limits

| Item | Default / limit (`pico2` / WeAct) |
|---|---:|
| Processes (`max_procs`) | 3 / 5 |
| Guest tasks (`guest_max_tasks`) | 3 / 5; mailbox max 8 (`72 B + 116 B` per task must fit 1 KB) |
| Threads per process | ARM root native 3 / 4 (main + second + `uos_threads_per_proc` 1 / 2); RISC-V root native 2; guest 1 active |
| TLB thread binds | 48 / 64 computed (`MAX_PROC_SLOTS` 16 × (2 + `uos_threads_per_proc`)); configure cap 64 |
| App terminals | 8 dynamic app channels + shell channel 0 |
| Process table entry | 936 B ARM / 912 B RISC-V (`pico2`); 960 B ARM / 912 B RISC-V (WeAct) |
| Process table total | 64 B of pointers; descriptors from the SRAM pool |
| Default stack / heap / thread stack | 8 / 4 / 2 KB (`pico2`); 12 / 6 / 3 KB (WeAct); stack cap 64 KB; 32 B rounding |
| Heap growth | native up to 7 extra regions from SRAM pool; guest up to 4 regions via RPC |
| Args / string buffer | up to 8 words, 128 bytes |
| Return/atexit list | dynamic list from process heap (no fixed 16 cap) |
| Unwind tables | ARM fixed registry `DL_EXIDX_MAX = max(16, 4 × MAX_PROC_SLOTS)` = 64 on both; RISC-V dynamic list from process heap |
| Shared memory | 16 named segments, 1 MB total region, names < 24 chars |
| FAT32 names / transfer | 63-char long names; push limit 128 KB on both boards per file; seeded `.lib` ≤ 1 MB; seeded app ≤ app-store size |
| UART | 115200 8N1; one line; 8 app windows; 64 B input ring per app |
| Host portability gate | **44 passed / 0 failed** (includes `huge` fixture and stream-reloc tests) |
| Board validation | Boot self-test (`--all`): Pico 2 (28 December 2026, `--all` and the test apps): **219 / 0** on both roots; WeAct RP2350B (28 December 2026, `--all` and the test apps): **219 / 0** on both roots |

# 5. Module D — SCL: the runtime ELF linker/loader

## 5.1 What for / why

Apps and libraries are **not linked executables**. They are `ET_REL`
relocatable ELF objects produced by `gcc -r`. SCL's `scl::reloc` is a
small freestanding C++ ELF loader/linker built into the OS (running on
Core 0). It exists because:

- the OS must load and link arbitrary apps/libraries **at `exec` time** on
  a microcontroller with no host linker present;
- imports must resolve against the OS/supervisor export tables and against
  other libraries discovered on the SD card;
- multiple libraries and cyclic dependency groups must be linked together
  in one module set;
- code must be streamed directly into Flash XIP without a whole-code RAM
  buffer;
- the loader must work identically for ARM and RISC-V relocations and on
  both roots;
- it must be **freestanding and allocation-free** (no `malloc`, no heap,
  no OS file I/O inside SCL; the OS supplies byte sources, scratch,
  flash sink and directory entries).

`scl::static` (hosted, RAM copy, `ET_DYN`, no R-X flash) and standard PIC
`-fPIC -shared` (not workable for this toolchain/architecture) are not
used. The detailed PIC alternative is analysed in `PIC.md`; the
implemented design is ET_REL + SCL and `.unix_share` fixed-VA libraries
for global sharing.

> **In plain English — linking on the microcontroller.**
> Normally a PC linker combines `.o` files and libraries into an
> executable with fixed addresses before you run it. Here, every `.elf`
> is still an `ET_REL` object: a bundle of sections with symbol names and
> “fix-up” records (relocations). At `exec`, the OS finds the libraries
> the app needs, scans their symbols, picks addresses for code and data,
> and applies all fix-ups itself. This is why the same app file can run
> on the ARM root or the RISC-V root, can be cached in Flash, and can use
> Flash-resident code without first allocating a full-size RAM copy.

## 5.2 Where it is

| Piece | Location | Role |
|---|---|---|
| SCL library | `build/xpacks/@dan-maio/SCL-shared-new/` (cloned by `scripts/clone-deps.sh`) | `scl::reloc` source, ELF reader, ARM/RISC-V relocation appliers |
| SCL patches | `patches/SCL-shared-new/0001`–`0007` | `load_no_init`, `section_ranges`, `load_split_no_init`, `load_split_set_no_init`, `ext_first`, streamed split-set (`measure_split_set_no_init` / `load_split_set_stream_no_init`), `MAX_SECTIONS = 64` |
| ELF fix patch | `patches/elf32_read_parse-new/0001-...` | ARM `R_ARM_THM_JUMP24` tail-call check fix |
| App/library linker scripts | `tests/rp2350-unix-lite/apps/app_elf.ld`, `app_elf_eh.ld`, `tests/rp2350-unix-mixt/elf-app.mk` | Merge sections to ≤ 64, keep `.unix_share`, RISC-V `.eh_frame` variant |
| OS integration | `main.cpp` (`proc_spawn`, `lib_scan`, `cache_*`, `unit_get`, `app_link`, `elf_needs`, `share_map_process`, flash store, runtime constructors) | Policy, filesystem, storage, process and runtime around SCL |
| Guest side | `rv_sup.c`/`arm_sup.c` and `*_rt.c` | Run already-linked guest app, provide C/C++ runtime and trap/RPC bridge; loading itself is always on Core 0 |

## 5.3 How it works

### 5.3.1 The file format and build contract

- App: `main(argc, argv)` via libunix `crt0`, file `name-arm.elf` or
  `name-riscv.elf`; **ET_REL**; `-fno-pic` (no GOT/PLT); no TLS.
  - ARM flags: `-mcpu=cortex-m33 -mthumb -mfloat-abi=hard
    -mfpu=fpv5-sp-d16 -mlong-calls`.
  - RISC-V flags: `-march=rv32imc_zicsr_zifencei_zba_zbb_zbs -mabi=ilp32
    -mcmodel=medany -mno-relax -msmall-data-limit=0` (board compile uses
    the RP2350 extensions in `cmake/board-rp2350-riscv.cmake`; app flags
    in `elf-app.mk` are the ones listed here).
  - Common: `-Os -ffreestanding -nostdlib -r -Wl,--force-group-allocation
    -T app_elf.ld`; strip unused symbols after partial link.
- Library: same but **no `crt0`/main**; `name-arm.lib` / `name-riscv.lib`;
  libunix and libgcc (without the unwinder) linked in, then libunix/libgcc
  symbols localized by `cmake/gen-lib-loc.py` so only the library's own
  globals are exports.
- `app_entry` must exist; apps receive a pointer to `unix_args_t` (max 8
  args / 128 chars) and a `unix_api_t*` syscall table in `__unix_sys`.
- C++ with exceptions/RTTI uses the OS runtime for native apps and the
  supervisor runtime for guests; RISC-V exception modules use
  `app_elf_eh.ld` and `crtbegin`/`crtend` so `.eh_frame` registers each
  module; ARM uses sorted `.ARM.exidx` tables.
- `.unix_share`: a non-empty ELF section marker in one source of a
  self-contained library opts that unit into global fixed-VA sharing.

> **In plain English — `ET_REL`, symbol, relocation, `.unix_share`.**
> An **ELF** file is the standard Unix object/executable format. An
> `ET_REL` ELF is an intermediate object: it contains compiled sections
> (`.text` code, `.rodata` constants, `.data` initialised variables,
> `.bss` zero variables, arrays of constructors, unwind tables, etc.) and
> a symbol table. A **symbol** is a name (function or variable) with a
> placeholder address. A **relocation** is an entry saying “patch the
> instruction/word at offset X so it refers to symbol S + addend”. The
> `.unix_share` **section marker** is just a tiny non-empty read-only
> section named `.unix_share`; its presence tells the loader “this
> library is self-contained and may be shared globally at a fixed data
> address” (the actual marker text is ignored).

### 5.3.2 `exec` end to end

1. **Open and validate:** shell `exec` (or `spawn`) picks a free process
   slot, opens `APP.elf` from FAT32 as a random-access `byte_source`,
   checks ELF magic/ISA (`e_machine` 40 ARM or 243 RISC-V), reads
   `.unix_needs` (`UNIX_APP_NEEDS`: stack/heap/thread stack/flags;
   defaults 8/4/2 KB on `pico2` and 12/6/3 KB on WeAct; 32 B rounding;
   stack cap 64 KB; heap cap pool size).
2. **Discover libraries:** `lib_scan` examines the app's undefined
   symbols not supplied by the OS or guest supervisor. It lists the
   ISA's `*-arm.lib` / `*-riscv.lib` files dynamically from FAT32, reads
   each needed file (caching raw copies in the flash store as
   `FK_LIBFILE`), and builds the closure, following each library's
   imports recursively. Caps: **15 libraries per app** (`kMaxLibs = 16`
   including the app) and **64 sections per module**. On this no-PSRAM
   build, libraries without a globally shared unit are linked into the
   app's `FK_APP` group; a library that imports from the app stays
   app-linked too.
3. **Look up cache:** compute keys from app name/size/CRC, ISA, build id
   (which includes object-header format tag `dyn-share-objhdr-v5`) and
   library CRCs; look for a valid `FK_APP` entry in the profile's app
   store (1 MB `pico2` / 12 MB WeAct). On a hit, code is already in Flash
   and only globals need copying/restoring; no linking or card read of
   code is needed.
4. **On a miss — stream to flash:**
   - `measure_split_set_no_init()` computes exact code/data/exidx sizes
     without copying.
   - `load_split_set_stream_no_init()` reads and relocates code in
     scratch-sized chunks in ascending run-address order and writes it
     through a 4 KB sector sink directly into a flash extent; it streams
     exports and sorts `.ARM.exidx`; writable sections go to a RAM data
     area (the 24 KB SRAM cache-globals block, or fixed-VA template).
   - The loader is freestanding; caller supplies `scratch` (≥ 32 B),
     `exidx` scratch (8 B per entry, 4-byte aligned), RAM for writable
     data, FAT/byte source, and flash transaction/retry handling. It does
     not register unwind tables, run constructors, or commit directory
     metadata; the OS does.
   - On success, the OS writes the object header + code/data and then the
     directory entry last (power-cut-safe alternating copies).
5. **No RAM loader:** if the app cannot be linked into flash (store full
   of running apps, globals do not fit, link error), `exec` refuses it
   and says why.
6. **Allocate process memory and launch:** allocate heap
   and main-stack blocks from the SRAM pool (`proc_take_sram`), reserve
   the globals block from the 24 KB cache region, set up `tlb_space_t`,
   `lib_hdr_t` (528 B rounded to 8), `__unix_sys`, constructor/unwind
   metadata; map fixed-VA `.unix_share` units via `share_map_process`;
   run constructors dependency-first, then `app_entry` → `libunix crt0`
   → `main`; native apps run in µOS++ threads, guests are filled into
   mailbox task slots and run by the Core 1 supervisor. Destructors and
   `atexit` run in reverse on exit.

> **In plain English — cache hit vs cache miss.**
> A **cache hit** means the app is already present in the Flash app store
> with the same file CRC, ISA, firmware build id and library CRCs. Its
> code and exports are already at fixed flash addresses, so `exec` only
> copies its initial globals (`.data`) into its SRAM cache block, clears
> `.bss`, allocates heap/stack, and jumps to the entry point. A **cache
> miss** means the OS must read the ELF from SD, measure sections, stream
> the relocated code through a 4 KB scratch sector into a newly allocated
> Flash extent, write its header and initial data, then add a directory
> entry; the next `exec` will be a hit. The first run of an app (or after
> changing the app or firmware) is slower because it writes Flash sectors.
> It is not using a CPU data cache — “cache” here means “saved linked
> copy in Flash”.

### 5.3.3 Shared-library families

| Kind | Where code is linked | Code execution | Writable globals | Flash store entry | Copies |
|---|---|---|---|---|---|
| Per-app library (imports app symbol or depends on one) | With app in one `FK_APP` group | Flash XIP | App's 24 KB SRAM cache-globals block | `FK_APP` | Per app |
| Ordinary self-contained library (no-PSRAM profiles) | Linked with the app in its `FK_APP` extent | Flash XIP extent | App's 24 KB SRAM cache-globals block (fresh per exec) | `FK_APP` (+ raw `FK_LIBFILE`) | Per app |
| Ordinary shared library (upstream PSRAM build, reference only) | Once per slot (`FK_LIBUNIT`) | Flash XIP extent | Slot's 64 KB PSRAM library window | `FK_LIBUNIT` | Up to 6, one per slot |
| `.unix_share` self-contained marked library | Once globally per ISA (`FK_LIBSHARE`) | Flash XIP extent | Private CoW VRAM pages at fixed `share_va` in `0x61B00000`–`0x61EFFFFF` | `FK_LIBSHARE` | One per ISA, all apps/slots share code/template |

- Each unit's **initial data image** is stored in the flash extent; on
  cache hit/exec the OS copies it into the destination globals block and
  zeroes `.bss`. For `FK_LIBSHARE`, the template is mapped CoW; code and
  exports are already final.
- A raw `.lib` file is cached once per ISA as `FK_LIBFILE`; it is read
  from Flash XIP to link. `lib rm NAME` drops units and dependent apps and
  refuses while any such entry is running.
- `lib_hdr_t` holds `__unix_sys`, per-library constructor/destructor
  ranges and unwind ranges; `LIB_HDR_MAX = 16`.
- Shared libraries require all `.unix_share` dependencies to be marked
  themselves; mixing an unmarked/legacy dependency falls back to ordinary
  linking. The marker is ignored when no flash store is available.

> **In plain English — how one library serves many processes here.**
> On this no-PSRAM port, an ordinary library is not loaded separately per
> slot: its relocatable code is linked together with the app into that
> app's `FK_APP` Flash extent, and its writable variables are simply part
> of the app's 24 KB SRAM globals block. So two apps using the same
> ordinary library each have their own copy of its code (in their own
> Flash extent) and their own globals. By contrast, an `.unix_share`
> library is linked only **once per ISA** into a global `FK_LIBSHARE`
> extent; all apps execute the same Flash code, and each process maps the
> same fixed **virtual** data address to its own private CoW page. Thus
> “one copy of code/template, one private copy of writable variables per
> process” applies only to the `.unix_share` flavor.

### 5.3.4 Flash app store, cache policy and persistence

| Property | Value |
|---|---|
| Store base / size | `pico2`: `0x10300000`, **1 MB** (`0x10300000`–`0x103FFFFF`); WeAct: `0x10400000`, **12 MB** (`0x10400000`–`0x10FFFFFF`) |
| Directory | Two alternating copies of 16 KB at base and base+0x4000; each **256 × 64 B slots** (slot 0 superblock, entries 1..255 usable); generation + per-sector CRC32 + entry CRC |
| Extent area | base+0x8000 to base+size−0x1000; 4 KB aligned, first-fit; last 4 KB sector is scratch/test |
| Entry kinds | `FK_APP`, `FK_DATA` (WeAct only), `FK_LIBUNIT` (upstream format retained, not created here), `FK_LIBFILE`, `FK_LIBSHARE` |
| Extent header | `flash_obj_hdr` ≤ 4 KB inside the first sector: names/keys/offsets/code/data/runtime metadata/needs/libfiles/units/exports/share VA/CRC |
| Cache keys | App/name hash, file size + CRC32, ISA, build ID (FNV-1a of OS exports + supervisor + object-header format tag `dyn-share-objhdr-v5`), library CRCs and unit extents/generations |
| Cached apps cap | `kMaxCachedApps = 48` (block-table limit); globals live in the fixed **24 KB SRAM cache-globals region** (`s_sram_cdata_storage`), not PSRAM |
| Concurrent instance rule | One running instance per cached `FK_APP` entry; a second concurrent instance gets its own flash copy (another `FK_APP` entry) |
| Eviction/invalidation | Changed file/library CRC or build ID misses; old same-name non-running entries replaced; oldest unused entries evicted when store/dir/globals region full; `lib rm`/`flash rm`/`flash clear`; stale object-header entries dropped at boot |
| Persistence | Cache entries and (WeAct) data files survive reset/power cycle while firmware build ID and SD files match; data files live until erased/removed |
| Flash writer | SRAM-resident `.data.ramfunc`; cleans 16 KB XIP cache; saves/restores QMI Flash settings (and PSRAM registers if upstream; no PSRAM here); ROM erase/program/flush; Core 1 parked per XIP-off section; SRAM 4 KB staging from pool; up to ~81 ms sector erase documented |
| Data files | `pico2`: `flash_data_files=0` → `flash put` prints disabled and returns; WeAct: `flash put FILE [NAME]` reads the whole FAT32 file into one SRAM pool block, then writes it into an `FK_DATA` extent; `sys_flash_map` returns XIP pointer; `sys_flash_mmap` read-only VRAM view; `sys_flash_mmap_rw` private CoW VRAM view |

> **In plain English — why a flash cache needs a directory, CRC and
> power-cut safety.**
> Flash stores bytes persistently but is written sector-by-sector and can
> lose power in the middle of an erase/program. A cached app occupies a
> contiguous **extent** of sectors; its first sector has a header with
> the app name/keys/sizes and CRC32 of the content. The directory is a
> separate small index of 64-byte entries mapping names to extents. The
> OS keeps two identical-size directory copies (A/B alternating): to
> commit a change it writes the *other* copy completely, writes its
> superblock last (the superblock contains CRCs of all four sectors), then
> makes it the active copy. If power dies mid-write, the old copy's
> CRCs still validate and the new incomplete copy is ignored. **CRC32**
> is just a checksum; a wrong checksum means “torn or garbage, ignore”.
> The 24 KB SRAM cache-globals region is separate: that is where a cached
> app's live mutable variables live while it runs, because Flash cannot
> be written like RAM.

### 5.3.5 SCL placement on the three media

| Medium | What SCL/app-loading uses |
|---|---|
| **Flash** | SCL code is part of the kernel XIP image; app store holds `FK_LIBFILE` raw `.lib` copies, `FK_APP` linked app+library code/initial globals, `FK_LIBSHARE` global code/templates, `FK_DATA` (WeAct), directory copies and scratch sector |
| **SRAM** | SCL static workspace/scan arrays and caller-provided scratch/exidx/stack; linker/loader runs on Core 0; SRAM pool blocks for app heap/main stack; 24 KB cache-globals blocks; 4 KB flash staging |
| **microSD** | Source `.elf` and `.lib` files on FAT32 Partition 1; user/data files for `flash put`; raw Partition 2 only for VM cold swap |

### 5.3.6 SCL dimensions, measurements and limits

| Item | Value / limit |
|---|---:|
| ELF input | `ET_REL` only, non-PIC (`-fno-pic`), no GOT/PLT, no TLS |
| Modules per set | `MAX_SET = 16` (app + **15 libraries max**) |
| Sections per module | `MAX_SECTIONS = 64` (linker script merges C++ sections) |
| Streaming sink | One contiguous final run-address range, **ascending order**, no scatter/back-patch; `.ARM.exidx` appended at end |
| Caller scratch | `scratch` ≥ 32 B; `exidx` scratch = 8 B per entry, 4-byte aligned; writable data needs RAM area |
| Symbol resolution order | OS/supervisor exports first, then shared units/global fixed-VA, then app group, then app last (patch 0006 `ext_first`) |
| App/library file limits | seeded `.lib` ≤ 1 MB; seeded app ≤ app-store size (1 MB `pico2` / 12 MB WeAct; kernel and `rv_sup_xip` must fit below store); push over serial ≤ 128 KB on both boards and free pool block |
| App store | `pico2`: 1 MB, data files off; WeAct: 12 MB, data files on; in both: two 16 KB directory copies, 256 × 64 B slots incl. superblock (255 usable entries per copy), 4 KB extents, last 4 KB scratch, max 48 cached app entries, 24 KB fixed SRAM cache globals |
| Max libraries per app group | 16 entries (app + 15 libraries); library files on card are listed dynamically (no fixed 24-file cap) |
| `huge` fixture | optional, not in default seed: 8,000 functions + 32,768-word table; loaded ~306,944 B ARM / ~363,614–363,616 B RISC-V; files **587,388 B / 687,192 B**; built by `make -C tests/rp2350-unix-mixt/huge`; copy to FAT32 or seed with `--app` (not `--push`) |
| Validation | host gate **44 passed / 0 failed**; boot self-test (`--all`) Pico 2 (28 December 2026, `--all` and the test apps): **219 / 0** on both roots; WeAct RP2350B (28 December 2026, `--all` and the test apps): **219 / 0** on both roots; `huge` optional checks run only if `huge-arm.elf` is on card, no default 44-check board pass recorded with `huge` |

# 6. How the four modules cooperate during one `exec`

1. **OS / shell (Module C)** receives `exec APP.elf`. It chooses a free
   slot, opens the FAT32 file as a random-access byte source, validates
   the ELF machine and reads `.unix_needs`.
2. **SCL / OS library scan (Module D)** finds missing imports and their
   library closure. The OS caches raw `.lib` files as `FK_LIBFILE`,
   classifies dependencies, and groups cycles.
3. **OS cache lookup** checks the flash directory. A hit points directly
   at an `FK_APP` extent; a miss lets SCL measure and stream relocations
   into a new flash extent, with globals staged in the 24 KB SRAM cache
   block (or a fixed-VA template for `.unix_share`).
4. **SMMU (Module B)** supplies the process address space:
   `tlb_space_init` creates the ASID/space; L1/VMA/L2 tables come from
   the 48-table SRAM pool on demand; fixed-VA `.unix_share` mappings are
   installed per process.
5. **TLB (Module A)** begins translating the process's VRAM accesses as
   soon as code touches `0x60000000`–`0x61FFFFFF`. On misses, the SMMU
   walks tables, allocates SRAM frames, evicts to SD if needed and inserts
   the Soft-TLB entry.
6. **OS launch** allocates SRAM pool blocks for heap and main stack,
   builds `lib_hdr_t`, registers unwind tables, sets `__unix_sys`, runs
   library and app constructors, then starts native µOS++ threads or a
   Core 1 guest supervisor task.
7. **Runtime:** native code executes XIP from Flash only;
   VRAM data access traps/emulates; syscalls go direct (native) or through
   mailbox RPC (guest); FAT32 files and (WeAct) flash data files stay
   accessible; shared memory coordinates cross-ISA apps.
8. **Exit/kill:** destructors and `atexit` run in reverse; TLB space,
   frames and pool blocks are returned; the cached flash entry and its
   SRAM cache-globals block persist for the next run.

> **In plain English — one `exec` as a relay race.**
> The shell asks the OS for a process slot; the loader parses the file and
> finds libraries; then either the Flash cache already has linked code or
> SCL relocates it into a new Flash extent. Next the OS gives the process
> its fake-memory map (an address space with an ID) and pool memory for
> heap/stacks. From then on every trapped VRAM access goes through the
> TLB/page-table/SMMU machinery, while normal SRAM/Flash instructions run
> at full speed. When the app exits, its virtual pages and pool blocks are
> reclaimed, but its linked Flash cache entry and globals reservation can
> be reused next time.

# 7. Memory and storage roles — one master table

| Medium | What lives there | Who uses it | Persistence / concurrency | Capacity / limit |
|---|---|---|---|---:|
| **Flash (4 MB pico2 / 16 MB WeAct)** | Kernel image XIP, embedded seed arrays, `rv_sup_xip`, app store (directory, cached app/lib extents, raw `.lib`, shared fixed-VA units, WeAct data files, scratch) | CPU XIP / Core 0 loader / Core 1 guest runtime | Persistent; written on cache miss, WeAct `flash put`, directory commit; Core 1 parked during write | 4/16 MB; kernel ends 0x100fd9d0 / 0x101106b8 (pico2), 0x100fe4d0 / 0x10111228 (WeAct) with 64 seeds; app stores 1 MB / 12 MB |
| **SRAM (520 KB)** | Hot MMU/TLB/emulation code, kernel `.data/.bss`, stacks, heap 32 KB / 53 KB, process table 64 B (descriptors from the pool), `s_sram` arena 224/192 KB (`pico2`) or 224/192 KB (WeAct) (frames + pool), 96 KB page-table pool, 32 KB swap bitmap, 24 KB cache globals, supervisors + mailbox, TLB/SHM/store state | Both cores; SMMU frames; process pool; supervisors | Volatile; hot code/data copied from Flash at boot; pool/frames dynamic; cache globals reserved per cached entry | 520 KB total; lower 512 KB used; top 8 KB unused; floor 64 KB frames; pool max 160/128 or 160/128 KB |
| **PSRAM** | **none** | — | — | no PSRAM chip; PSRAM keys in JSON unused (`PICO2_NO_PSRAM=1`) |
| **microSD (SPI0 GPIO16–19, 12 MHz)** | Partition 1 FAT32: `.elf` apps, `.lib` libraries, user/log/data source files; Partition 2 optional raw cold swap up to 1 GB | OS FAT32 driver and SMMU SD backend, under shared TLB/SD port lock | Persistent across reboot; swap content invalid/reset at boot; FAT files persist | FAT names up to 63 chars; 1 GB max swap; 262,080 slots for 1,024 MiB partition; 32 KB bitmap in SRAM |

> **In plain English — “placement” is just which chip holds which bytes.**
> Flash = non-volatile, read XIP, written rarely (kernel, cached code,
> WeAct data files). SRAM = fast volatile working memory (frames, stack,
> heap, tables, globals of cached apps, bitmaps). microSD = huge but slow
> non-volatile storage (FAT32 files) plus an optional raw scratch partition
> for cold VRAM pages. There is no PSRAM chip on these boards, so every
> tier that says “PSRAM” in upstream documents simply does not exist at
> run time here.

# 8. The limits that matter most

## 8.1 Hard / software limits

| Area | Limit | Where it comes from | Consequence |
|---|---:|---|---|
| Processes | 3 `pico2` / 5 WeAct default; up to 11 mailbox tasks (guest_max_tasks); 8 app terminals | `os_config*.json`, `max_procs`, process table, pool, 8 terminals | More apps share one pool; >8 have no mux window |
| Address spaces | 16 (`TLB_MAX_SPACES`) | `tlb_smmu.h` | Independent from process count but table pool also limits simultaneous tables |
| Threads/binds | ARM-root native threads: 2 + `uos_threads_per_proc` (3 `pico2` / 4 WeAct); RISC-V native 2; guest 1; TLB bind table 48 / 64 (`MAX_PROC_SLOTS` 16; configure cap 64) | `main.cpp`, `os_config*.json`; TLB port | More threads cost heap stacks and bind slots |
| Stack/heap | Defaults 8/4/2 KB (`pico2`) or 12/6/3 KB (WeAct); stack cap 64 KB; heap can grow by 7 native regions or 4 guest regions | `UNIX_APP_NEEDS`, `unix_abi.h`, `kHeapGrowRegions`, `RT_HEAP_RGNS` | Overflow not caught by MPU on main stack; big buffers belong in VRAM |
| VMAs per space | 85 | one 2 KB table (`TLB_MAX_VMAS`) | Each `mmap`/VMA region consumes a VMA; no dynamic chaining beyond table |
| Page tables | 48 × 2 KB = 96 KB SRAM | `l2_tables = 48`, `g_l2_sram` | Shared among L2 tables (1 MB each) and L1/VMA tables; 32 tables cover a full 32 MB space, leaving 16 for L1/VMA |
| Fixed-VA window | 4 MB `0x61B00000`–`0x61EFFFFF` | `posix.h` | Reduces auto `mmap` to 27 MB; shared library data templates + private CoW pages use it |
| SHM | 1 MB global region `0x61F00000`, 16 named segments, name < 24 chars | `posix.h`, `tlb_shm.c` | Each segment has 4 KB guard; segment + guard ≤ 1 MB |
| Swap | SD Partition 2 optional, 1 GB max, bitmap max 262,144 slots; 32 KB SRAM bitmap; no PSRAM fast tier | `os_config*.json`, `tlb_core`, `TLB_MAX_SWAP_SLOTS` | If Partition 2 absent, only resident SRAM frames; SD much slower than SRAM |
| Flash app store | 1 MB `pico2` / 12 MB WeAct; 256 × 64 B directory slots incl. superblock; 4 KB extents; last 4 KB scratch; max 48 cached apps; one running instance per cached app | `main.cpp`, `os_config*.json`, `kMaxCachedApps` | Full store/24 KB globals region evicts oldest unused; changed file misses; WeAct data files consume entries/extents |
| App/library modules | ≤15 libraries/app, `MAX_SET=16`, `MAX_SECTIONS=64` | SCL patch 0007 | More libraries/sections refused at link |
| ELF features | non-PIC `ET_REL`, no TLS, no GOT/PLT; no `std::string`/iostreams unless exported/library | SCL/app build contract | `-fno-pic` required; C++ header-only templates work; broader C++ library code must be in a `.lib` |
| Seeded files | `.lib` ≤ 1 MB; app ≤ app-store size (1 MB / 12 MB); pushed file ≤ 128 KB on both boards; kernel + `rv_sup_xip` must fit below store | `cmake/seed-apps.py`, `xfer.py`, linker asserts | App store and SRAM pool bound sources; push borrows largest free pool block |
| Flash writes | Core 1 parked while XIP off; sector erase documented up to ~81 ms; typed UART can be lost; cache miss slow | flash writer | Avoid unnecessary misses; cached `exec` is fast but still XIP from Flash |

## 8.2 What is *not* a fixed partition

- The process table has 3/5 entries, but app memory is **not** a fixed
  per-slot partition: code, globals, heap and stacks are placed at `exec`
  in the relevant blocks; the pool is shared and first-fit with size
  classes (small blocks `< 8 KB` from top, larger first-fit from bottom).
- The SRAM arena is shared: TLB frames and process pool borrow/give pages
  dynamically down to the 64 KB TLB floor.
- The flash app store is a cache plus optional data store, not a RAM
  partition: entries are created on first use, evicted when full, and
  persist across reboots.
- The swap bitmap stores only allocation bits; swap slots are reusable
  scratch, not persistent data.

> **In plain English — what “first-fit”, “fragmentation” and “shared
> arena” mean.**
> The SRAM pool is one list of free gaps. When a process asks for a heap
> or stack block, the allocator finds the first gap large enough (or for
> small blocks, packs from the top). Because existing blocks cannot move
> (SRAM has no MMU to remap them), many small blocks can leave gaps that
> are too small for a big block — that is **fragmentation**. The design
> mitigates it by putting small blocks at the top, big blocks from the
> bottom, and lending/borrowing whole 4 KB pages between the TLB and the
> pool, but it cannot compact memory.

# 9. Measured behavior and verification status

The repository records the following observations. Values inherited from
upstream docs are labelled; there is **no dedicated Pico 2 / WeAct
throughput benchmark** for streamed loading or SD swap in the current
tree. In particular, the upstream Waveshare benchmark table (PSRAM QMI
125 MHz, 56 MB/s DMA, 41.66 MHz SPI1, PIO SDIO) does not describe this
no-PSRAM 12 MHz SPI0 build and must not be quoted as Pico 2 results.

| Measurement / check | Result |
|---|---:|
| Documented Soft-TLB hit / full page-table walk | **~2.12 µs / ~4 µs** (inherited/architecture values; no dedicated Pico 2 re-measurement) |
| SD swap copy | implemented as CPU-driven SPI0 multi-block transfer; no dedicated Pico 2 ms-per-page measurement recorded |
| `sdbench` command | exists: 256 KB write/read + word verify over SPI0; no baseline result recorded here |
| Flash sector erase | documented up to **~81 ms** per sector in the upstream documentation; flash writer parks Core 1 per XIP-off sector |
| Host portability + stream-reloc gate | **44 passed / 0 failed** (`make -C tests/rp2350-unix-mixt/host test`) |
| Boot self-test (`--all`) | Pico 2 (28 December 2026, `--all` and the test apps): **219 / 0** on both roots; WeAct RP2350B (28 December 2026, `--all` and the test apps): **219 / 0** on both roots |
| Optional `huge` fixture | built by `make -C tests/rp2350-unix-mixt/huge`; loaded ~306,944 B ARM / ~363,614 B RV; files 587,388 B / 687,192 B; `test-shell.py` runs both checks only when `huge-arm.elf` is on card; not in default 64-seed board baseline |

> **In plain English — “measured” vs “documented”.**
> The numbers in this table are of two kinds: measured/tested facts from
> the host and board runs (44/44, 219/0, 219/0), and architecture/timing
> values carried over from the project's earlier documentation. The host
> gate is a Linux test suite that checks the portable app/library logic
> and stream loader; it does not touch the RP2350 hardware. Board tests
> actually flash an RP2350 board and read the UART. Timings such as
> ~2.1 µs hit or 81 ms sector erase are useful orders of magnitude, not
> guarantees; if you need Pico 2-specific SD or swap timings, run
> `sdbench`/`bench` on the board and record them.

# 10. Why the design is shaped this way

- **Why no hardware MMU?** The RP2350 has MPU/PMP protection, not a
  page-table MMU. `libtlb_smmu` turns the MPU/PMP into a trap window and
  emulates accesses, giving virtual memory, isolation and swapping in
  software. The cost is ~2 µs per trapped data access; code runs from
  Flash/SRAM at full speed and never from VRAM.
- **Why is the window only 32 MB here?** Without PSRAM the page tables
  must fit in SRAM. 48 × 2 KB = 96 KB holds 32 L2 tables (one per 1 MB of
  window) plus L1/VMA tables; the upstream board put 256 tables (512 KB)
  in PSRAM and had a 256 MB window. A 32 MB window still offers 27 MB per
  process plus 4 MB fixed shared-library data plus 1 MB SHM.
- **Why two-level tables and 48-entry pool?** A flat table for 32 MB is
  8,192 × 8 B = 64 KB per address space, too much for several processes.
  Sparse L1 → L2 structure allocates a 2 KB table only for a touched
  1 MB region. L1/VMA table use is on demand, so an app that never maps
  VRAM pays no table slots.
- **Why a software TLB with ASIDs and zero-IPI shootdown?** Without a
  hardware TLB every access would walk SRAM tables; the 32-entry cache
  avoids most walks and ASID tags avoid flushing on thread switches. Both
  cores share SRAM, so direct invalidation under SIO spinlock 31 is cheaper
  than an IPI.
- **Why no PSRAM tier?** The standard Pico 2 and WeAct RP2350B boards
  have no PSRAM chip. SRAM is the only fast physical memory; dirty pages
  spill directly to optional SD Partition 2. The PSRAM keys and backends
  stay in the shared source tree so the upstream Waveshare board still
  builds, but on these profiles `PICO2_NO_PSRAM=1` compiles the PSRAM path
  out.
- **Why does flash code cache work without PSRAM?** Streaming SCL patch
  0007 writes relocated code directly into a Flash extent through a 4 KB
  sector scratch buffer, so code size is bounded by the app store (1 MB /
  12 MB), not by SRAM. Cached app globals still need a writable fixed
  address, so a 24 KB SRAM cache-globals region replaces the upstream
  PSRAM `Cache Data` area. An app that cannot fit the 24 KB globals
  region or the store is refused: there is no RAM loader.
- **Why two roots and Core 1 hot-switch?** RP2350 lets each socket choose
  Arm or RISC-V at reset (`ARCHSEL`). Booting the OS natively in either
  ISA and switching only Core 1 lets the same image run both ISA apps
  without reflashing. The cost is guest cooperation (one thread, one core,
  mailbox round trips, slow VRAM traps).
- **Why ET_REL + SCL instead of linked executables?** There is no host
  linker/MMU on the RP2350; apps and libraries must be discovered and
  linked at `exec`, cached in Flash, and share fixed-VA data templates.
  SCL is freestanding, small and patched for ARM and RISC-V relocations;
  streaming patch 0007 removes the old whole-code RAM staging.
- **Why non-PIC and why fixed-VA `.unix_share`?** Non-PIC `ET_REL` is
  simple and fast; ordinary libraries are linked with the app into its
  Flash extent and share the app's SRAM globals block. A global library
  with fixed virtual data addresses can share one code copy across all
  processes without GOT/PIC ABI changes, but every writable access traps;
  it is restricted to cold/state-light self-contained libraries.
- **Why a flash app store with two directory copies?** Flash is larger
  than SRAM and persistent; caching linked code avoids repeated SD reads
  and rerelocations. Alternating 16 KB directory copies with
  superblock/sector/entry CRCs make power-cut writes safe; old entries
  survive until the new commit; eviction keeps the newest working set.
- **Why separate heap and stack blocks?** Cached app
  globals already live in the 24 KB cache region, leaving only heap and
  stack to allocate from the shared pool. Separate blocks let a small
  2 KB stack and a growing heap fit independently around fragmentation.

# 11. Source and documentation map

| Intended reader / task | Best files |
|---|---|
| Build, flash, tools, options, profile JSON | `README.md`, `README-PICO2.md`, `BUILD_AND_TEST_COMMANDS.md`, `docs/code_organization_and_build.md` |
| Virtual memory, SMMU, TLB, swap, shell, terminals, benchmarks | `docs/ABSTRACT.md`, `docs/ABSTRACT_explained.md`, `docs/TLB-SMMU-MIXT.md`, `example.md` |
| Step-by-step `exec`, library scan, cache, launch, kill | `execution_steps.md` |
| App/library store and shared-library design | `docs/libraries.md`, `docs/psram_flash_apps_design.md`, `PIC.md` |
| Writing/building apps and libraries; ABI and syscalls | `docs/new_app.md`, `docs/cpp_apps_design.md`, `docs/elf_combinations.md`, `tests/rp2350-unix-lite/unix_abi.h` |
| Dynamic memory analysis and implemented dynamic changes | `docs/dynamic_design.md` |
| Actual MMU/OS code | `tlb_smmu/src/`, `tlb_smmu/include/`, `tests/rp2350-unix-lite/main.cpp`, `fat32.cpp`, `libunix/`, `tests/rp2350-unix-lite/rv_sup/`, `tests/rp2350-unix-mixt/{arm_sup,shared}/` |
| Current compiled sizes/headroom | `build/<preset>/gen/os_config.h`, `build/<preset>/*.map` |
| Changes/patches | `patches/SCL-shared-new/`, `patches/micro-os-plus-iii/`, `patches/elf32_read_parse-new/` |
| Optional huge fixture and host tests | `tests/rp2350-unix-mixt/huge/`, `tests/rp2350-unix-mixt/host/` |
| Skills/agent rules for this repo | `.opencode/skills/`, `.opencode/agents/` |

# 12. Reconciliation notes: where older docs disagree with current code

This synthesis uses the current code, JSON profiles, linker maps and built
binaries where prose differs. Common stale statements still found in some
longer documents:

| Older statement / confusion | Current code/build truth in this tree |
|---|---|
| "PSRAM exists / PSRAM fast tier 5.5–6.5 MB / PSRAM app area / 256 MB window" | **No PSRAM** on both profiles (`PICO2_NO_PSRAM=1`); 32 MB window with 48 SRAM L2 tables (96 KB); PSRAM JSON keys are validation-only/unused; no PSRAM fast swap tier |
| "FLASH cache/app store disabled on Pico 2 / apps only load from SRAM" | **Flash app cache is enabled on both profiles** (streamed SCL patch 0007); `pico2` only disables **data files** (`flash_data_files=0`). It is the only way to run an app: there is no RAM loader |
| "32 VMAs per address space" | **85 VMAs** (`TLB_MAX_VMAS` = 2048/24, one 2 KB table) |
| "L1 directory 253 entries / 1 KB inside process-table entry" | L1 table is **256 entries, 1.5 KB payload in a 2 KB table**, allocated on demand from the 48-table SRAM pool; only 32 L1 entries are used by the 32 MB window; `tlb_space_t` is 20 B (pointers, ASID, hints) |
| "L2 tables in PSRAM / 512 KB pool / 256 tables" | **48 × 2 KB = 96 KB SRAM pool `g_l2_sram`**; shared by L2, L1 and VMA tables |
| "Flash directory 253 usable entries" (253 appears in several docs) | Each 16 KB copy has **256 × 64 B slots**; slot 0 is superblock, **entries 1..255 usable = 255 entries per copy** (two copies) |
| "Process-table entry about 3 KB" | **936 B ARM / 912 B RISC-V** (`pico2`); **960 B ARM / 912 B RISC-V** (WeAct); `s_procs` is 16 pointers (64 B); descriptors come from the pool |
| "Cached app: globals + heap + main stack in one pool block" | Cached path: globals/lib_hdr in 24 KB SRAM cache-globals region; heap (`p->blk`) and main stack (`p->stack_blk`) are **separate** SRAM pool blocks |
| "Guest heap fixed / no guest heap / RISC-V apps have no heap" | Both ISAs have heaps; native heaps grow up to 7 extra regions from SRAM pool; guest heaps grow up to 4 extra regions via `RV_RPC_HEAP_GROW` (no PSRAM heap area on this port) |
| "Fixed 16-entry atexit table" | Dynamic linked list whose nodes come from the process heap (`app_atexit_push`); no fixed 16-entry table |
| "Default app sizes 16/8/4 KB, 6 processes" | `pico2` defaults 8/4/2 KB (stack/heap/thread stack), max_procs at most 3; WeAct 12/6/3 KB, at most 5; `mat-arm`/`mat-riscv` declare 16 KB stack |
| "Fixed 4 MB shared-library window at 0x61000000–0x61EFFFFF or 15 MB window 0x6F..." | Active `VRAM_WINDOW_MB=32 <64` gives **4 MB at `0x61B00000`–`0x61EFFFFF`**; page `0x61B00000` is `__unix_sys`; data starts `0x61B01000`; SHM is `0x61F00000`–`0x61FFFFFF`. `0x61000000` / 15 MB / 0x6F belong to upstream 256 MB window |
| "SHM at 0x6FF00000 / 0x60000000–0x6FFFFFFF" | Active SHM is **`0x61F00000`–`0x61FFFFFF`** (1 MB); trap window is `0x60000000`–`0x61FFFFFF` (32 MB) |
| "Upstream SD 3.44 MB/s / 41.66 MHz SPI1 / PIO SDIO / PSRAM 71 µs DMA" | Not applicable to this port: microSD is **SPI0 GPIO16–19 at 12 MHz**; PIO SDIO is rejected; PSRAM/DMA backend is compiled out; no Pico 2-specific throughput benchmark recorded |
| "Threads per process 6×4 / 24 binds / 6 procs" | `pico2`: max_procs 3, uos_threads_per_proc 1, TLB binds 48, ARM native thread slots 3, RISC-V native 2, guest 1; WeAct: 5 procs, uos 2, binds 64, ARM native 4, RISC-V native 2 |
| "Internal main.cpp header says 256 MB VRAM, 256 MB in unix_abi.h comments, PSRAM table pool in tlb_smmu.h comments" | Those comments are inherited from upstream and stale for this port; actual active geometry is 32 MB / 48 SRAM tables / 4 MB fixed window / 1 MB SHM; code constants and maps above are authoritative |
| "Guest heap fixed; growing heap for guests not done (in cpp_apps_design §16)" | Implemented: `RV_RPC_HEAP_GROW` up to 4 extra regions; both `rv_rt.c` and `arm_rt.c` have `RT_HEAP_RGNS = 4`; tests exercise guest OOM growth |
| "Process memory one block with globals+heap+stack always" | No: globals in the SRAM cache region, separate heap and stack pool blocks |
| "Huge fixture is in seed / default board pass includes huge" | Not in default 64 seed; `huge` files are optional, built/copied/embedded with `--app`; default 44-check board runs do not include them |
| "`build/weact-arm` map is default 64-seed image" | A default 64-seed WeAct ARM build ends at `0x100fe4d0` (verified with a clean configure/build; `EXTRA_APPS=""`). Re-run default configure with `-DEXTRA_APPS=` after custom `--app` builds |

# 13. Closing summary in ten plain sentences

1. These two boards have no PSRAM and no hardware MMU, so `libtlb_smmu`
   fakes virtual memory in software inside a 32 MB trap window, holding
   live pages in 4 KB SRAM frames and spilling dirty pages to an optional
   raw microSD partition.
2. The TLB is a small per-core software lookup cache (32 entries, tagged
   by process ASID) in SRAM; hits avoid walking the page tables, and
   page-table changes shoot down stale entries in both cores directly.
3. Page tables are 48 two-KB tables in a 96 KB SRAM pool: L2 tables
   cover 1 MB each, L1 tables have 256 entries (32 used by the 32 MB
   window), and VMA tables hold up to 85 mapped ranges; a process with no
   VRAM mappings takes none.
4. VRAM has three regions: 27 MB per-process automatic range, a 4 MB
   fixed shared-library data window at `0x61B00000` (same virtual
   address in every process, private copy-on-write pages), and a 1 MB
   truly shared named-SHM window at `0x61F00000`.
5. A 32 KB SRAM **swap bitmap** tracks which of up to 262,144 4 KB swap
   slots are occupied; it stores allocation bits only, not page contents,
   and is cleared at boot.
6. The µOS++ OS layer gives a shell, processes, threads, guest execution
   on Core 1 through a mailbox RPC, FAT32 files over SPI0, virtual
   terminals, POSIX-style VM/SHM calls, and a 24 KB SRAM cache-globals
   region for cached apps.
7. Apps and libraries are relocatable `ET_REL` ELF objects; SCL links
   them at `exec`, streams relocated code directly into a flash app
   extent (1 MB `pico2` / 12 MB WeAct), and caches raw `.lib` copies
   (`FK_LIBFILE`) and global fixed-VA units (`FK_LIBSHARE`).
8. The cached path puts code in Flash XIP, globals in the 24 KB SRAM
   cache region, heap and main stack in separate SRAM pool blocks; guest and native heaps can grow dynamically.
9. Limits are explicit: 3 `/` 5 processes by profile, 32 MB window,
   48 page tables, 85 VMAs, 64 KB TLB floor, 96 KB/page-table + 32 KB
   bitmap + 24 KB cache globals in SRAM, 4 MB fixed-VA window limit,
   optional 1 GB SD swap, 15 libraries and 64 sections per module, and
   64 default seeded files.
10. Verification is a 44-test host gate plus the boot self-test on
    Pico 2 and WeAct RP2350B (`--all` and the test apps: Pico 2 219/0 on both roots; WeAct 219/0 on both roots); upstream
    PSRAM-speed benchmarks do not apply to this 12 MHz SPI0/no-PSRAM port.
