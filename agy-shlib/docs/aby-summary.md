---
title: "Agy-ShLib Plain-English Summary: With and Without PSRAM"
subtitle: "Why we built agy-tlb-smmu-symdb-8.x, how single-copy C++ shared libraries and virtual memory work, side-by-side Pico 2 (no PSRAM) vs. RP2350-PiZero (8 MB PSRAM), walkthrough example, and how to use it"
date: "2 January 2027"
---

# 1. The One-Minute Plain-English Picture

Imagine you have a tiny microcontroller board — a **Raspberry Pi Pico 2** (520 KB RAM, 4 MB Flash, no PSRAM) or a **Waveshare RP2350-PiZero** (520 KB RAM, 16 MB Flash, **8 MB PSRAM**) — with a microSD card plugged in. You want to put your programs (`.elf`) and reusable C++ shared libraries (`.lib`) on the SD card, plug it in, and run them — **without recompiling or reflashing your board**, **without wasting Flash by duplicating libraries**, and **without running out of 520 KB RAM** when an app processes megabytes of data.

Normally on a microcontroller like the RP2350, that is very hard because the chip has **no hardware MMU** (the silicon block that Linux PCs use to isolate processes and fake huge memory). The **`agy-tlb-smmu-symdb-8.x`** branch solves this cleanly in a minimal runtime of about 12,000 lines (**`agy-shlib/`**) that works in **both** repositories:

- **Without PSRAM** (`mmu-pico2-smp-8.x`, branch `agy-tlb-smmu-symdb-8.x` based on **patch-free `smp-8.1`**): standard **Pico 2** (4 MB Flash) and **WeAct RP2350B** (16 MB Flash), using only the 520 KB internal SRAM + Flash + microSD.
- **With 8 MB PSRAM** (`cortex-m33-pico2-smp-8.x`, branch `agy-tlb-smmu-symdb-8.x` based on **patch-free `smp-8.1`**): **Waveshare RP2350-PiZero** (16 MB Flash + **8 MB QMI QSPI PSRAM**), using the exact same code and API to unlock **256 MB virtual memory**, **+128 KB more free SRAM**, PSRAM-backed caches, and **10×–15× faster swap**. Both repos require **zero local patches** — all µOS++ and SCL commits are upstreamed and fetched directly by `scripts/clone-deps.sh`.

> **In one sentence — what `agy-tlb-smmu-symdb-8.x` gives you:**
> Every shared library is compiled with **ordinary relocation (`-fno-pic -r`)**, stored on the SD card, loaded **one single time in one Flash address**, and shared by **many apps at once** — even when the library and apps define **C++ virtual classes that call into each other in both directions** — while `libtlb_smmu` gives every app tens or hundreds of megabytes of virtual data memory.

---

# 2. WHY Did We Build This?

The earlier full Unix-like prototype (`RP2350-UnixMixt`) proved that a Software MMU (`libtlb_smmu`) and a relocatable ELF loader (`scl::reloc`) work great on the RP2350. However, using it for everyday embedded projects revealed **five practical pain points**:

| Problem in the Full Unix-Like OS | Plain-English Impact | How `Agy-ShLib` Fixes It |
|---|---|---|
| **1. Too big (~13,300 lines in `main.cpp`)** | Full Unix shell, terminal multiplexer, dual-ISA hot-swap supervisors (`rv_sup`/`arm_sup`), and 64 embedded test apps took >1 MB of Flash and most of SRAM. | Trimmed to a **204–248 KB firmware image** (about 12,000 lines), opening **3.5 MB** Flash store on Pico 2 and **15.5 MB** on RP2350-PiZero! |
| **2. Shared libraries were copied over and over** | On no-PSRAM boards, ordinary `.lib` files were linked separately inside *every* app that used them — wasting Flash and relinking time. | **Single-copy by default (`FK_SHLIB`):** every `.lib` links **once** in **one** Flash location and is reused by every app. |
| **3. Libraries couldn't freely call back into apps** | A single-copy shared library (`FK_LIBSHARE`) could not import symbols from a main app (e.g., subclassing an app's C++ virtual base class or calling an app-implemented method). | **Adaptive SRAM Veneers** let one Flash copy of a library call into *any* active app — even multiple apps concurrently — with zero Flash rewrites! |
| **4. Slow linear symbol search & missing C++ ODR rules** | `scl::reloc` scanned `.symtab` linearly on every external reference and treated weak (`STB_WEAK`) and strong (`STB_GLOBAL`) C++ symbols identically. | **Unified FNV-1a Symbol Index** resolves symbols in **1 to 2 probes ($O(1)$)** and enforces `STB_GLOBAL > STB_WEAK` canonical C++ vtable/RTTI rules. |
| **5. Rigid static SRAM slices** | Fixed `.bss` arrays (like a 24 KB region permanently reserved for *idle* cached apps' globals) wasted scarce SRAM. | **One unified dynamic memory manager (`mem_mgr`)** dynamically balances SRAM between apps and elastic TLB frames — and automatically plugs in 8 MB PSRAM when present! |

![Comparison: full RP2350-UnixMixt vs. minimal Agy-ShLib](../../docs/figures/agy_shared_lib/01_architecture_overview.svg){width=100%}

---

# 3. HOW Does It Work? (Plain English)

There are **six simple ideas** working together under the hood:

## 3.1 Pure Relocation (`-fno-pic -r`): No PIC, No GOT, No PLT

On Linux, shared libraries use Position-Independent Code (`-fPIC`) with complex Global Offset Tables (GOT) and Procedure Linkage Tables (PLT) — which either don't work on RISC-V microcontrollers or reserve precious ARM registers (`r10`) and break standard prebuilt libraries.

Instead, `Agy-ShLib` compiles every app (`.elf`) and every shared library (`.lib`) as a **plain relocatable object (`ET_REL`, via `gcc -fno-pic -r`)**. Think of an `ET_REL` file as a piece of furniture with empty address labels: *"put the address of function `X` right here."* When you run an app for the first time, the loader (`agy::reloc`) places the code into QSPI Flash, fills in all the real addresses once, and executes the code **directly from Flash (XIP)** at full 250 MHz speed!

## 3.2 One Library Copy in One Flash Place (`FK_SHLIB`), Many Apps

When **App 1 (`app_alpha`)** needs `libdsp-arm.lib`:

1. The loader reads `app_alpha`'s list of missing symbol names (there is **no manifest** and **no `-ldsp` link flag** required!) and finds `libdsp-arm.lib` on the microSD card.
2. It links `libdsp-arm.lib` **once** into **one** persistent Flash location (for example `0x10082000`), along with a compact hashed table of everything `libdsp` exports.
3. **What about `libdsp`'s writable global variables** (like a static counter `g_batches_done`)? Two apps cannot overwrite each other's counters! So the loader places `libdsp`'s globals at a **fixed fake address** inside the Software MMU (`0x61B01000` without PSRAM, or `0x6F001000` with PSRAM) and saves the initial values as a read-only template in Flash.
4. Every app gets its own **Address Space ID (ASID)**. When App 1 writes to `0x6F001000`, `libtlb_smmu` silently gives App 1 its own private 4 KB SRAM copy (**Copy-on-Write**). When App 2 writes to that *exact same address* `0x6F001000`, App 2 gets a *different* private 4 KB SRAM copy!
5. When **App 2 (`app_beta`)** and **App 3 (`app_gamma`)** launch later (or even at the exact same time!), `libdsp` is **NOT copied and NOT relinked** — all three apps jump straight into the **exact same Flash XIP instructions**!

> **Why C++ objects stay blazing fast:**
> Only *global/static* variables of a library live in Copy-on-Write virtual memory (~2.1 µs per access). Every **C++ object instance (`this`)** allocated by an app (`AlphaFilter flt;` on the stack, or `new DspMonitor(1)` on the heap) lives in **normal physical SRAM** — so reading and writing member variables inside a single-copy library runs at **full 250 MHz native speed with zero traps!**

## 3.3 Bidirectional Calls (`Lib → App`) via Adaptive SRAM Veneers

Now comes the cleverest problem: what if the **single Flash copy** of `libdsp` needs to call a function or C++ method **implemented by the main app** — and `app_alpha` implements it one way (`+1.5f`) while `app_beta` implements it another way (`-2.0f`)? Since `libdsp` lives in read-only Flash once, it cannot hardcode `app_alpha`'s address!

`agy::reloc` solves this with **16-byte Adaptive SRAM Veneers** — tiny, tiny "forwarding signposts" in executable SRAM:

- When `libdsp` is linked **once** into Flash, any unresolved app symbol (such as `Pipeline::app_bias()` or `IHostService::log_tag()`) is permanently pointed at SRAM signpost **`Veneer #k`** (e.g., `0x20008000`). Even `libdsp`'s C++ vtables in Flash `.rodata` simply store `0x20008001`!
- **Mode A — Single Active App (~12 nanoseconds, 0 traps!):** When only one app is running, the 16-byte SRAM slot is a **direct jump** to its function (`ldr.w pc, [pc, #4]` on ARM; `lui t0; lw t0; jr t0` on RISC-V). Calling from the library into the app takes a few CPU cycles and preserves every single integer, floating-point, and stack argument!
- **Mode B — Multiple Concurrent Apps (0 Flash edits!):** The instant `app_beta` launches *while `app_alpha` is still running*, the loader changes **one 32-bit word** of the SRAM signpost, so that it reads the target from the current app's per-ASID table (`0x61B00000 + k*4` on Pico 2, `0x6F000000 + k*4` on PSRAM boards) and tail-jump straight to `app_alpha` or `app_beta` according to whose thread is running! When one app exits, it automatically collapses back to Mode A! Because only one word changes, and a processor reads it whole, the other core may run through the signpost at that moment: it goes the old way or the new one, and both are right.
- **Guarded Partial-Subset Apps:** What if **App 3 (`app_gamma`)** only uses half of `libdsp` and never implements `IHostService`? Instead of refusing to load `app_gamma`, the loader points `app_gamma`'s unused veneer slots to a safe diagnostic trap (`__agy_unresolved_trap`), so `app_gamma` runs smoothly on the exact same Flash copy!

## 3.4 Extended Data Memory (`libtlb_smmu`)

Whenever an app or library calls `tlb_vmalloc(2 * 1024 * 1024)` (for example, a 2 MB signal buffer — nearly 4× larger than the RP2350's 520 KB SRAM!):

- `libtlb_smmu` hands back a virtual pointer in `0x60000000+` protected by the CPU's hardware MPU (ARM) or PMP (RISC-V).
- Every load/store traps cleanly into the SRAM-resident Soft-TLB engine, looks up the 4 KB page in **~2.1 µs** (on a TLB hit), performs the access in a real 4 KB SRAM frame, and returns transparently.
- When SRAM frames fill up, the oldest cold pages are evicted to **swap** — automatically using **PSRAM DMA (~130 µs)** first on 8 MB PSRAM boards, and spilling to **1 GB microSD Partition 2 (~1.2–2.0 ms)** when needed!

## 3.5 Five Caches Working Together for Speed

1. **C1 — 16 KB Hardware QMI XIP Cache:** Accelerates Flash XIP code, C++ vtables, and cached PSRAM reads automatically in silicon (~4–8 ns).
2. **C2 — Per-Core 32-Entry Soft-TLB:** Remembers recent `(ASID, page)` translations on Core 0 and Core 1 (~2.1 µs vs. ~4 µs page walk; zero-IPI shootdown).
3. **C3 — Unified Hashed Symbol Index + Flash Export Tables + Persistent Per-ISA SD Symbol DB (`sym_db`):** Replaces slow linear ELF scans with **$O(1)$ FNV-1a lookups** (1.07 probes/lookup on ARM, 1.18 on RISC-V) and adds a persistent Mini-LSM microSD symbol database (`SYMA_A/B.IDX` + `SYMA.LOG` for ARM, `SYMR_A/B.IDX` + `SYMR.LOG` for RISC-V) indexing all defined non-local symbols across `.lib` and `.elf` modules as a last-resort loader fallback (cutting cold-load SD opens by up to **9.25×**; see `agy-sym-db.md` / `agy-sym-db.pdf`).
4. **C4 — FAT32 Sector LRU Cache (`sd_fat_cache`):** Caches 8 sectors (4 KB in SRAM) or **16 sectors (8 KB in PSRAM)** while reading `.elf`/`.lib` files from microSD — measured **98% cache hit rate!**
5. **C5 — Persistent Dual-Copy Flash Store (`flash_store`) + Tiered Swap:** Linked `FK_SHLIB` and `FK_APP` images survive power cuts and reboots. On a **warm launch**, the loader checks the SD CRC32 and jumps straight to Flash XIP with **0 relinks and 0 Flash writes!**

## 3.6 With PSRAM vs. Without PSRAM — Side-by-Side Comparison

![Unified dynamic memory manager: Base Pico 2 (no PSRAM) vs. RP2350B + 8 MB PSRAM](../../docs/figures/agy_shared_lib/04_dynamic_sram_psram_map.svg){width=100%}

Both branches run the **exact same `agy-shlib/` architecture**, automatically adapting to the hardware:

| Feature | Without PSRAM (`mmu-pico2-smp-8.x`, Pico 2 / WeAct) | With 8 MB PSRAM (`cortex-m33-pico2-smp-8.x`, Waveshare RP2350-PiZero) |
|---|---|---|
| **QSPI Flash / XIP Store** | 4 MB Flash → **3.5 MB** store (Pico 2) / 16 MB → **15.5 MB** (WeAct) | 16 MB Flash → **15.5 MB** persistent XIP store |
| **Firmware Flash Size (measured)** | **204 KB** ARM / **246 KB** RISC-V | **206 KB** ARM / **248 KB** RISC-V |
| **Tier 0 Dynamic SRAM Arena (measured)** | **256 KB** ARM (`64` elastic frames) / **228 KB** RISC-V (`57` frames) | **384 KB** ARM (`96` elastic frames) / **356 KB** RISC-V (`89` frames) — **+128 KB reclaimed!** |
| **L2 Page Tables (2 KB each)** | 48 tables (**96 KB SRAM**) → **32 MB VRAM** | 256 tables (**512 KB PSRAM** @ `0x11000000`, 0 B SRAM!) → **256 MB VRAM** |
| **Fixed Shared-Lib VA Window** | **4 MB** (`0x61B00000`–`0x61EFFFFF`) | **15 MB** (`0x6F000000`–`0x6FEFFFFF`) |
| **Swap Bitmap (1 GB max)** | 32 KB in SRAM | 32 KB at top of PSRAM (`0x117F8000`, **0 B SRAM!**) |
| **Linker Hash, Scratch & FAT32 Cache** | Shared out of Tier 0 SRAM (8-sector / 4 KB FAT cache) | **1,024 KB Tier 1 PSRAM pool** (`0x11080000`–`0x1117FFFF`), **16-sector (8 KB) FAT cache** + app spill heaps! |
| **VRAM Swap Tiers & Speed** | Single tier: SPI0 microSD Partition 2 (~1.2–2.0 ms/page) | **2-tier (`TLB_SWAP_TIERED`)**: **~5.97 MB PSRAM DMA** (`0x15200000`, **~130 µs/page**, 10×–15× faster!) → **1 GB microSD** cold spill |
| **QMI Flash-Write Safety Rule** | All buffers in SRAM | `sector_buf` (4 KB Flash program buffer), SRAM veneers, and app stacks stay strictly in **`mem_tier::sram_only`** (safe when QMI XIP/PSRAM pauses during Flash writes!) |

---

# 4. Walkthrough Example: One C++ Shared Library, Three Main Apps (Both Directions!)

The included example (`agy-shlib/examples/`) demonstrates **every cross-module C++ virtual pattern at once** using **ONE single Flash copy** of `libdsp`:

![Reciprocal C++ virtual classes across one single-copy shared library and main apps](../../docs/figures/agy_shared_lib/03_bidirectional_cpp_virtual.svg){width=100%}

## The Cast of Characters (All Stored on the SD Card)

1. **`libdsp-arm.lib` (or `libdsp-riscv.lib`) — The Single-Copy Shared Library (`examples/libdsp.cpp`)**
   - Creates virtual base class **`dsp::IFilter`** with pure virtual `process(float x) = 0` (to be overridden by each app!) and default virtual `gain()` returning `2.0f`.
   - Creates split virtual class **`dsp::Pipeline`**: implements `Pipeline::run(IFilter*, float* vram_buf, size_t n)` in the library, while leaving **`Pipeline::app_bias()` undefined** so each main app supplies its own bias!
   - **Reciprocally**, subclasses the main app's own virtual base class **`app::IHostService`** as **`class DspMonitor : public app::IHostService`**, overriding `on_batch(float avg)` inside the library while calling the app's inherited `this->log_tag()`!
   - Keeps a private per-app batch counter `g_batches_done` at fixed VA (`0x61B01000` / `0x6F001000`, Copy-on-Write per ASID).

2. **`app_alpha-arm.elf` — Main App 1 (`examples/app_alpha.cpp`)**
   - Implements `app::IHostService::log_tag()` → returns `"ALPHA"`.
   - Implements `dsp::Pipeline::app_bias()` → returns **`+1.5f`**.
   - Subclasses `dsp::IFilter` as `AlphaFilter(scale = 3.0f)` (`x * 3.0 * gain()`).
   - Allocates a signal buffer in **`tlb-smmu` VRAM** (`agy_vmalloc`), runs `pipe.run(&flt, sig, N)` → `1.0 × 3.0 × 2.0 + 1.5 = 7.50`, then receives a `DspMonitor` from `libdsp` and calls `mon->on_batch(7.50)`.

3. **`app_beta-arm.elf` — Main App 2 (`examples/app_beta.cpp`)**
   - Runs against the **EXACT SAME Flash copy of `libdsp`**!
   - Implements `app::IHostService::log_tag()` → returns `"BETA"`, `Pipeline::app_bias()` → **`-2.0f`**, and `BetaFilter(scale = 0.5f)` → `1.0 × 0.5 × 2.0 - 2.0 = -1.00`.

4. **`app_gamma-arm.elf` — Main App 3 (`examples/app_gamma.cpp`)**
   - A **partial-subset app** that implements `GammaFilter` and `Pipeline::app_bias() = +10.0f` → `12.00`, and **never defines `app::IHostService` at all!**
   - Still shares the **exact same Flash copy of `libdsp`**, with its unused `IHostService` veneers safely routed to `__agy_unresolved_trap`.

## What Happens Step by Step at Runtime

1. **`app_alpha` starts:** `agy::reloc` discovers `libdsp` from `app_alpha`'s undefined symbols, links `libdsp` **once** into Flash (`shlib_links = 1`), patches `libdsp`'s vtables with SRAM Veneers `#0..#2` (in **Mode A**, ~12 ns direct jump to `app_alpha`), and prints:
   ```text
   [ALPHA] DspMonitor(ch=1, #1) avg=7.50
   ALPHA batches=1 avg=7.50
   ```
2. **`app_beta` starts (even while `app_alpha` is still running!):** `agy::reloc` reuses the **same** `libdsp` Flash copy (`shlib_links` stays `1`, `refcount = 2`), gives `app_beta` its own ASID + fresh CoW page for `g_batches_done`, and automatically flips SRAM Veneers `#0..#2` to **Mode B** (per-ASID dispatch at `0x6F000000 + k*4`) with **zero Flash writes**, printing:
   ```text
   [BETA] DspMonitor(ch=2, #1) avg=-1.00
   BETA batches=1 avg=-1.00
   ```
3. **`app_gamma` starts:** Attaches to the **same** `libdsp` (`refcount = 3`), binds `Pipeline::app_bias` to `app_gamma`, routes unused `IHostService` slots to `__agy_unresolved_trap`, and prints `GAMMA batches=1 avg=12.00`.
4. **`app_alpha` runs a second time:** **Warm Flash Cache Hit!** The files are read once to check their CRC-32; nothing is linked, erased or written, and the app starts from the Flash.

---

# 5. HOW TO USE IT (Step-by-Step Guide)

## 5.1 Verify Everything on Your Linux PC First (No Hardware Needed)

From either repository (`cortex-m33-pico2-smp-8.x` with PSRAM, or `mmu-pico2-smp-8.x` without PSRAM):

```sh
git checkout agy-tlb-smmu-symdb-8.x
make -C agy-shlib/tests test
```

What this single command builds and verifies:

1. Compiles `libdsp.so`, `native_alpha`, and `native_beta` natively on Linux and runs them to confirm reciprocal C++ virtual dispatch (`[ALPHA] avg=7.50`, `[BETA] avg=-1.00`).
2. Cross-compiles the **real** ARM Cortex-M33 and RISC-V Hazard3 `ET_REL` binaries (`libdsp-{arm,riscv}.lib` and `app_{alpha,beta,gamma}-{arm,riscv}.elf`) with `-fno-pic -r`.
3. Runs `test_agy_loader` (**1,706 checks**, the same in both repositories), testing `mem_mgr` (SRAM-only & 8 MB PSRAM), `sd_fat_cache` LRU hits, `flash_store` NOR physics & power-cut recovery, `sym_index` C++ ODR weak/strong precedence, persistent per-ISA Mini-LSM `sym_db` (dual-ISA, A/B compaction, power-cut recovery, 30-line paged `symdb dump`, and 32-lib cold-load benchmarks), and real ARM + RISC-V single-copy loading with Mode A ↔ Mode B veneers and 256 MB VRAM (`0x6F001000`). It also tests the C++ library, libraries that need each other, the sizes of the tables, and libraries named in the arguments. All tests in tables: `cpp-agy.md`, section 12.

## 5.2 Build the RP2350 Firmware & SD-Card Modules

### On Waveshare RP2350-PiZero (8 MB PSRAM — `cortex-m33-pico2-smp-8.x`)

```sh
cd cortex-m33-pico2-smp-8.x/agy-shlib

# ARM Cortex-M33 SMP (16 MB Flash, 8 MB PSRAM, 256 MB VRAM)
cmake --preset agy-arm   && cmake --build --preset agy-arm

# RISC-V Hazard3 SMP (16 MB Flash, 8 MB PSRAM, 256 MB VRAM)
cmake --preset agy-riscv && cmake --build --preset agy-riscv

# Interactive shell only (skip boot demos & tests — same presets in both repos)
cmake --preset agy-shell-arm   && cmake --build --preset agy-shell-arm
cmake --preset agy-shell-riscv && cmake --build --preset agy-shell-riscv
```

Outputs, in the main folder of the repository:

- Firmware ELF: `build/agy-arm/agy-shlib-arm.elf` (or `build/agy-riscv/agy-shlib-riscv.elf`)
- SD-card files: `build/agy-arm/sdcard/{libdsp-arm.lib, app_alpha-arm.elf, app_beta-arm.elf, app_gamma-arm.elf}`, and the larger C++ example `{libbroker-arm.lib, libcompute-arm.lib, app_mt_cpp-arm.elf, app_mt_cpp2-arm.elf}`, the shared-memory example `{app_prod-arm.elf, app_cons-arm.elf}`, and the C++ library `libcxx-arm.lib`

### On Standard Pico 2 / WeAct RP2350B (No PSRAM — `mmu-pico2-smp-8.x`)

```sh
cd mmu-pico2-smp-8.x/agy-shlib

cmake --preset agy-arm       && cmake --build --preset agy-arm       # Pico 2 ARM (4 MB Flash)
cmake --preset agy-riscv     && cmake --build --preset agy-riscv     # Pico 2 RISC-V (4 MB Flash)
cmake --preset agy-weact-arm && cmake --build --preset agy-weact-arm # WeAct ARM (16 MB Flash)
cmake --preset agy-psram-arm && cmake --build --preset agy-psram-arm # Optional PSRAM ARM build
```

## 5.3 Deploy to the Board & microSD Card

1. Format your microSD card with **Partition 1 = FAT32** and (optionally) **Partition 2 = raw swap (`0x82`, up to 1 GB)** using `scripts/format-sdcard.sh`.
2. Copy the built `sdcard/*.lib` and `sdcard/*.elf` files onto Partition 1's root directory.
3. Flash `agy-shlib-arm.elf` (or `agy-shlib-riscv.elf`) over SWD/OpenOCD (or UF2) and open UART0 at **115200 8N1**.
4. At boot, the firmware initializes `mem_mgr` (auto-detecting 8 MB PSRAM when present), starts `libtlb_smmu` + Core 1 SMP, mounts FAT32, initializes the Flash XIP store, auto-runs `app_alpha`, `app_beta`, `app_gamma`, `app_alpha` again from the Flash, then `app_mt_cpp` and `app_mt_cpp2`, and prints its status. With only `libdsp` and its three apps on the card, on a PSRAM board:
   ```text
   === Agy-ShLib Status (RP2350 + 8 MB QMI PSRAM) ===
     Tier 0 SRAM : 384 KB total, ... pages lent (TLB floor 16)
     Tier 1 PSRAM: ACTIVE (8 MB QMI) @ 125 MHz (dyn pool .../1024 KB, L2 512 KB -> 256 MB VRAM, ipc 512 KB, swap 6112 KB)
     Direct SHM  : 512 KB (PSRAM @ 0x11180000, 0 B used, 0 segs)
     Tiered Swap : PSRAM fast R=... W=... | SD cold R=... W=...
     Flash XIP   : 15872 KB store, ..., 1 shlibs (1-copy), 3 apps
     Loader      : shlib links=1 hits=3 | app links=3 hits=1 | veneers=3 (A=3 B=0)
   ```

## 5.4 Write & Build Your Own Shared Library and App

1. **Create a shared header** (`my_iface.hpp`) declaring any virtual base classes or functions shared between library and apps. Remember to give every polymorphic base class one out-of-line **key function** (such as `virtual ~MyBase();`) in its owning module so its vtable is emitted cleanly once.
2. **Build your `.lib` (no `crt0`):**
   ```sh
   xpacks/.bin/arm-none-eabi-g++ -mcpu=cortex-m33 -mthumb -mfloat-abi=hard \
     -mfpu=fpv5-sp-d16 -mlong-calls -Os -ffreestanding -nostdlib -fno-pic \
     -std=gnu++20 -fno-exceptions -fno-rtti -fno-threadsafe-statics \
     -r -Wl,--force-group-allocation -T agy-shlib/ld/agy_et_rel.ld \
     mylib.cpp -o mylib.full
   xpacks/.bin/arm-none-eabi-objcopy --strip-unneeded -R .comment -R .ARM.attributes \
     mylib.full mylib-arm.lib
   ```
3. **Build your `.elf` app (include `crt0_agy.c`, NO `-lmylib` flag needed!):**
   ```sh
   xpacks/.bin/arm-none-eabi-g++ -mcpu=cortex-m33 -mthumb -mfloat-abi=hard \
     -mfpu=fpv5-sp-d16 -mlong-calls -Os -ffreestanding -nostdlib -fno-pic \
     -std=gnu++20 -fno-exceptions -fno-rtti -fno-threadsafe-statics \
     -fdata-sections -r -Wl,--force-group-allocation -T agy-shlib/ld/agy_app_rel.ld \
     -x c++ agy-shlib/examples/crt0_agy.c myapp.cpp -o myapp.full
   xpacks/.bin/arm-none-eabi-objcopy --strip-unneeded -R .comment -R .ARM.attributes \
     myapp.full myapp-arm.elf
   ```
4. **Copy `mylib-arm.lib` and `myapp-arm.elf` onto the microSD card** — the loader automatically discovers `mylib-arm.lib` by undefined symbols, links it once in Flash (faster the first time with `myapp p1 p2 (mylib)` or `run myapp (mylib)`), binds any `Lib → App` callbacks through SRAM veneers, and shares it across every app you build!

---

# 6. Advanced C++20 Example: Multi-Library Dependencies, Templates, Exceptions & µOS++ SMP Threads

In addition to the minimal `-fno-exceptions -fno-rtti` `libdsp` example, **both** repositories (`mmu-pico2-smp-8.x` without PSRAM and `cortex-m33-pico2-smp-8.x` with 8 MB PSRAM) ship a complete **C++20 multi-library, multithreaded, exception-enabled** showcase compiled with `-fexceptions -frtti -fno-pic -r`:

- **`libbroker-<arch>.lib` (Single-Copy Library #1):** Exports a `std::exception` hierarchy with RTTI (`BrokerError` → `RangeError`, `QueueClosedError`), explicit C++20 template instantiations (`broker::BoundedQueue<JobPacket, 16>` and `<JobResult, 16>`) protected by µOS++ `Mutex` + `CondVar` + exception-safe `LockGuard`, and calls back into the active app's `broker::app_validate_job()` via an **Adaptive SRAM Import Veneer**.
- **`libcompute-<arch>.lib` (Single-Copy Library #2 — depends transitively on `libbroker`):** `agy::reloc` resolves `libcompute → libbroker` **directly in Flash XIP (0 veneers)** so templates and RTTI `_ZTI*` data resolve natively. Exports template `compute::StatsReducer<T>`, virtual `compute::IWorkerTask`, and `run_worker_pool()`, which spawns real **µOS++ IIIe SMP worker threads** (`agy::rtos::Thread`, `Mutex`, `Semaphore`) inheriting the app's `tlb-smmu` ASID/VRAM space.
- **`app_mt_cpp-<arch>.elf` & `app_mt_cpp2-<arch>.elf`:** Two independent apps sharing the **same single Flash copies** of `libbroker` and `libcompute` (`shlib_links == 2`, zero duplicates!) with different policies (`STRICT-100` vs. `POSITIVE-500`). Throwing `broker::RangeError` from the app **straight back through the tail-jump SRAM veneer into `libbroker`** unwinds `~LockGuard<Mutex>()` cleanly without deadlocking, and worker threads catch exceptions by `const std::exception&` and inspect them via cross-library RTTI `dynamic_cast<const broker::RangeError*>` — using per-thread `__cxa_get_globals`, ARM `.ARM.exidx` (`dl_exidx_register`), and zero-terminated RISC-V DWARF `.eh_frame` (`__register_frame_info`).

---

# 7. What Was Tested on Real Boards, and the Limits to Know

## 7.1 Board Results (2 January 2027, with `sym_db`)

The firmware built with `-DAGY_BOARD_TEST=ON` writes its modules to the microSD card, syncs the per-ISA `sym_db`, runs every example app and the regression apps, and counts the checks.

| Board | ISA | Result (`agy-tlb-smmu-symdb-8.x`) | Main stack never used |
|---|---|---|---:|
| RP2350-PiZero (8 MB PSRAM) | ARM | **84 passed, 0 failed** | **3,644 B** |
| RP2350-PiZero (8 MB PSRAM) | RISC-V | **83 passed, 0 failed** | **3,072 B** |
| Pico 2 (no PSRAM) | ARM | **84 passed, 0 failed** (85 after a restart) | **6,508 B** (after a restart) |
| Pico 2 (no PSRAM) | RISC-V | **83 passed, 0 failed** (84 after a restart) | **3,072 B** |
| WeAct RP2350B (no PSRAM) | ARM | **84 passed, 0 failed** | **3,644 B** |
| WeAct RP2350B (no PSRAM) | RISC-V | **83 passed, 0 failed** | **3,072 B** |

The main stack is 12,288 bytes. All six configurations passed with 0 bytes SRAM leaked.

On ARM there is one check more than on RISC-V (`LDREX`/`STREX` in virtual memory).

## 7.2 Limits

- **A library CAN use an app's variables and type information (RTTI)** (up to 128 in total, 32 per app, and 1 MB for all together), when the app is built with `-fdata-sections -T agy_app_rel.ld` (the default for all `.elf` apps). Each imported app variable or `_ZTI*` record gets its own per-ASID `tlb-smmu` pages, so concurrent apps stay isolated while sharing one copy of the library. Apps built without `-fdata-sections` are refused cleanly with `data_import` and the symbol's name. For hot values, a getter function is still faster than a ~2 µs virtual-memory trap.
- **The loader looks at all `.lib` files of the ISA on the card,** each one once. Put shared library names inside parentheses to separate them from `main()` execution parameters: `app_work p1 p2 (libwork)` or `run app_work (libwork)` (comma- or space-separated inside `(...)`). Named libraries are searched first, in any order, and only if something is missing the others too. Names may have up to 63 characters.
- **Tables:** 16 apps at the same time (without PSRAM about 11: the page tables end first), 32 libraries for one app, 64 in use, 512 functions of apps that libraries call, 48 threads. What is over a limit is refused with an error.
- **A module can use only the functions that the firmware gives,** and those of other modules, among them `libcxx.lib`. A missing function in an app is reported at the start (`symbol_not_found`); in a library, only when it is called.
- **The standard C++ library is there in part:** `libcxx.lib` on the card gives `std::vector`, `std::string`, `std::map`, `std::thread`, `std::mutex`, `std::async`, `thread_local` and many others, one copy for all apps. Not there: `<iostream>`, `<sstream>`, `std::format`, and a date (the clocks count from the start of the board). The full list, with what to use instead: `cpp-agy.md`, section 5.5.
- **`std::atomic` works between threads on both cores,** in apps and libraries, with three limits: it is slow in a library (virtual memory), not safe in the PSRAM, and 8 bytes or more use a mutex, so never in an interrupt.
- **A `std::shared_ptr` may be shared by threads on both cores,** if all modules that use it are built with `-isystem agy-shlib/libcxx/include`, as the projects do. The object itself still needs a lock if two threads change it.
- **Stacks are small:** 8 KB for an app, 6 KB for a thread unless it asks for more. Big data goes in virtual memory (`agy_vmalloc`).
- **The same app may run more than once at the same time.** Each has its own variables, and its own linked copy in the Flash.
- **Libraries that need each other** (up to 16 in a ring) share functions, variables, classes and exceptions. The loader first gives each one its place, then links all of them against those addresses, and writes the directory once. If one file changes, all of them are linked again. The order of their global constructors is not right for all: details in `cpp-agy.md`, section 5.9.
- **Apps in the background:** `spawn app_prod app_cons` starts several apps and gives the prompt back; `ps`, `wait` and `kill` look after them. `kill` only asks: an app ends when it looks at `agy_should_stop()`. `Ctrl-C` ends a `wait`, not the apps.
- **Memory shared by apps** (`agy_shm_open`): 2 KB without PSRAM, 512 KB with it, 16 segments. A segment stays after its apps end, until somebody removes its name (`shm rm`, `agy_shm_unlink`); its memory is free when the last app has closed it. An app that ends closes its segments by itself. Details: `agy-spawn.md`.
- **If the card is full,** the symbol database cannot grow. It says `NOT COMPLETE`, and the loader searches the libraries itself: slower, and right.
- **A changed file is noticed at the next start of an app.** A library that is in use stays as it is until the last app that uses it ends. A changed library also relinks the libraries that use it, and a changed firmware relinks everything.

Why these limits exist, and how to write a test that respects them: `cpp-agy.md`. All the tests, and what each one brings: section 12 there.
