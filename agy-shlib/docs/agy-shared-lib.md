---
title: "Agy-ShLib: Minimal Single-Copy Shared Libraries & Extended Virtual Memory on Pico 2"
subtitle: "Analysis of RP2350-UnixMixt (tlb-smmu + scl::reloc) and architecture of a minimal, relocation-only, bidirectional C++ shared-library runtime with caching, dynamic SRAM, and PSRAM extension"
date: "2 January 2027"
---

# 1. Executive Summary & Design Goals

This document presents (1) a focused engineering analysis of the existing **RP2350-UnixMixt** repository (`mmu-pico2-smp-8.x`, combining `libtlb_smmu`, `scl::reloc`, FAT32 microSD storage, and a Unix-like OS on Raspberry Pi Pico 2), and (2) the complete architectural specification for a **much simpler, minimal project (`Agy-ShLib`)** built on the same proven hardware principles while lifting the existing loader's key shared-library limitations.

> **Hardware note — Internal SRAM vs. External PSRAM (and SDRAM terminology).**
> The Raspberry Pi Pico 2 (**RP2350A**) and WeAct **RP2350B** have **520 KB of internal SRAM** (`0x20000000`–`0x20081FFF`) and **no hardware SDRAM controller**; expanded RP2350B boards (such as Pimoroni Pico Plus 2 or Waveshare RP2350B) add **8 MB of external QMI QSPI PSRAM** (`0x11000000` cached / `0x15000000` uncached). Throughout this design, the dynamic memory allocator manages **Tier 0 = internal SRAM** as the primary dynamic working RAM and supports a clean runtime plug-in for **Tier 1 = external PSRAM** (and uses the exact same `mem_tier` interface if ported to an MCU with external SDRAM).

## Requirements-to-Architecture Matrix

| Requirement | Minimal `Agy-ShLib` Solution |
|---|---|
| **Extended data usage via `tlb-smmu`** | Reuse `libtlb_smmu` (ARMv8-M MPU / RISC-V PMP trap window, 2-level page tables, 32-entry per-core ASID Soft-TLB, `tlb_vmalloc`/`tlb_mmap`, raw SD swap Partition 2). Provides **32 MB VRAM** on base Pico 2 and **256 MB VRAM** when PSRAM is present. |
| **Pure relocation build only** | All apps (`.elf`) and shared libraries (`.lib`) remain standard `-fno-pic -r` relocatable ELF objects (`ET_REL`) — **no `-fPIC`, no `-shared`, no GOT/PLT, no `r10` reservation**. Works uniformly on ARM Cortex-M33 (`SHT_REL`) and RISC-V Hazard3 (`SHT_RELA`). |
| **Shared libs loaded ONE time in ONE place** | Every `.lib` is linked **once** into **one** persistent QSPI Flash XIP extent (`FK_SHLIB`). Code and `.rodata` (including C++ vtables) execute directly in place from that single copy for every app. Writable library globals live at a fixed VA (`0x61B01000+`) mapped Copy-on-Write per app ASID. |
| **All apps and libs use external symbols of each other** | New loader **`agy::reloc`** (evolved from `scl::reloc`) adds a **Unified Hashed Symbol Index** (with `STB_GLOBAL > STB_WEAK` C++ ODR rules) plus **Adaptive SRAM Import Veneers**: unresolved app-provided symbols inside a single-copy library bind through tiny 16 B SRAM trampolines that run at ~12 ns (single-app) or per-ASID (concurrent multi-app) without rewriting Flash. |
| **Reciprocal C++ virtual classes (Lib ↔ App)** | Full Itanium C++ ABI support in both directions: a library defines virtual base classes overridden or method-implemented by the main app, **and** the main app defines virtual base classes subclassed/implemented by the library — while multiple apps share the **same single Flash copy** of the library. |
| **Caches for speed-up** | 5-layer caching stack: (C1) 16 KB QMI Hardware XIP Cache, (C2) Per-Core Soft-TLB, (C3) Unified Hashed Symbol Index + Flash Export Tables, (C4) FAT32 Cluster & Sector LRU Cache, (C5) Persistent Flash Linked-Image Store + Tiered Swap. |
| **SD card storage** | microSD over SPI0 holds all `.elf` apps and `.lib` libraries on FAT32 Partition 1 (`RP2350DATA`) and optional raw 4 KB swap on Partition 2. |
| **Minimal dynamic SRAM + PSRAM extension** | Single unified dynamic memory manager (`mem_mgr`) with elastic TLB frames (`tlb_frames_lend`/`return`), eliminating fixed `.bss` partitions (like the 24 KB cache-globals reserve). Runtime QMI probe automatically offloads L2 tables, swap bitmap, fast swap, and spill heaps to PSRAM. |

---

# 2. Analysis of the Existing `mmu-pico2-smp-8.x` Codebase

A direct audit of the repository's source code (`tlb_smmu/`, `tests/rp2350-unix-lite/main.cpp`, `build/xpacks/@dan-maio/SCL-shared-new/`, `cmake/`, `os_config*.json`) and documentation (`scl-tlb-smmu-synt.md`, `scl-static.md`, `docs/shared_libraries_explained.md`, `docs/dynamic_design.md`, `docs/cpp_apps_design.md`, `docs/libraries.md`) shows an impressively complete Unix-like prototype, alongside clear opportunities for radical simplification and loader generalization.

> **This chapter was written before `Agy-ShLib`.** It describes the Unix-like OS of `smp-8.1`, which is still in this repository. Sizes and names are those of that time.

## 2.1 Measured Baseline of the Current System

| Subsystem | Location in Repo | Current Role & Measured Footprint |
|---|---|---|
| **Software MMU (`libtlb_smmu`)** | `tlb_smmu/src/` (`tlb_core.c`, `tlb_vma.c`, `tlb_emulate.c`, `tlb_emulate_rv.c`, `tlb_mpu.c`, `tlb_pmp_rv.c`, `backends/`) | Traps `0x60000000`–`0x61FFFFFF` (32 MB on Pico 2; 256 MB on PSRAM). 48 × 2 KB L2 tables (**96 KB SRAM**), 32 KB swap bitmap, `tlb_g` (~7.9 KB), 32-entry 2-way ASID Soft-TLB per core (**~2.1 µs hit**, ~4 µs walk). Supports `backend_memory` (PSRAM DMA, ~130 µs), `backend_sdcard` (SPI0, ~1.16 ms read / ~2.0 ms write), and `backend_tiered`. |
| **ELF Relocator (`scl::reloc`)** | `build/xpacks/@dan-maio/SCL-shared-new/{include,src}/reloc/` *(patch-free `smp-8.1`: all SCL & µOS++ changes upstream)* | Freestanding `ET_REL` loader (~1,204 LOC in `reloc-loader.cpp`). Supports ARM `SHT_REL` and RV32 `SHT_RELA`, split code/data placement, chunked 4 KB streaming (`measure_split_set_no_init`, `load_split_set_stream_no_init`), sorted `.ARM.exidx`. Caps: `MAX_SECTIONS = 64`, `MAX_SET = 16`. |
| **Unix-like OS Shell & Loader** | `tests/rp2350-unix-lite/main.cpp` (~13,300 LOC) + `fat32.cpp` + `libunix/` | Full shell, PTY mux (`mux.py`), 64–76 seeded binaries, dual-ISA Core 1 hot-switch supervisors (`rv_sup` 8 KB SRAM + 34 KB Flash XIP; `arm_sup` 20 KB SRAM + 1 KB mailbox), POSIX SHM (`0x61F00000`), dual-copy 16 KB Flash App Store directory (`1 MB` at `0x10300000` on Pico 2; `12 MB` at `0x10400000` on WeAct). |
| **SRAM Budget (Pico 2 ARM)** | `os_config.json`, `unix.ld` | 520 KB total: `.data`+hot MMU 26 KB + `.bss` 412 KB (includes 224 KB `s_sram` arena, **96 KB** `g_l2_sram`, **32 KB** swap bitmap, **24 KB** `s_sram_cdata_storage`) + 32 KB µOS++ heap + 8 KB boot stack + 16 KB top reserve (`rv_sup`/mailbox) + 16 KB spare. |

## 2.2 Critical Limitations Found in the Current Loader & OS

1. **Ordinary shared libraries are NOT single-copy on no-PSRAM Pico 2:**
   In `main.cpp`, when `!app_area_ok()` (no PSRAM), every unmarked library (`shp`, `shq`, `prov`, `cons`, `bcsha`, etc.) is downgraded to `s.shared[q] = false` and linked directly inside each app's `FK_APP` extent. A library ends up stored as a raw copy (`FK_LIBFILE`) **plus** one linked copy inside *every* app that imports it — rapidly exhausting Pico 2's 1 MB Flash store.
2. **Single-copy `FK_LIBSHARE` cannot import symbols from the main app:**
   The `.unix_share` mechanism (`unit_get()` in `main.cpp`) only permits self-contained libraries. Any library that imports a symbol from an app (such as `cbk` calling `app_cb`, or a library subclassing an app's virtual C++ base class) is forced off `FK_LIBSHARE` and duplicated per app (`app_dep[q] == true`).
3. **Linear symbol scanning during relocation ($O(R \cdot M \cdot S)$):**
   In `reloc-loader.cpp`, `reloc::sym(const module&, string_view)` linearly scans the entire `.symtab` and compares strings through `byte_source::read_at()` on *every* external symbol lookup, with only a 1-entry `last_si` cache (`sym_env_src`). For C++ modules with dozens of vtable, typeinfo, and cross-module method relocations, this causes excessive Flash/SD reads and CPU cycles during cold loads.
4. **Missing ELF weak/strong (`STB_WEAK` vs. `STB_GLOBAL`) precedence:**
   `reloc::sym` checks only `(st_info >> 4) != 0` (skipping `STB_LOCAL`) and returns the *first* matching symbol across modules. In C++ without explicit key functions, GCC emits weak vtables (`_ZTV*`), inline virtual methods, and RTTI (`_ZTI*`) across multiple modules. Without `STB_GLOBAL > STB_WEAK` priority and canonical weak deduplication, strong definitions can be shadowed and RTTI/vtable pointer identity breaks.
5. **Rigid static SRAM partitions & Unix-like complexity (~13.5k LOC):**
   The fixed **24 KB** `s_sram_cdata_storage` holds globals blocks permanently for *idle* cached apps (evicting apps from Flash just because 24 KB filled up). Dual-ISA hot-switching (`rv_sup`/`arm_sup`), PTY multiplexing, user-mode transitions, and 64 embedded seed apps add ~10,000 lines of code unrelated to shared-library execution.

## 2.3 What to Keep vs. What to Drop

![Architecture comparison: full RP2350-UnixMixt vs. minimal Agy-ShLib](../../docs/figures/agy_shared_lib/01_architecture_overview.svg){width=100%}

| Keep (Proven High-Value Core) | Drop (Unnecessary Complexity for Minimal Project) |
|---|---|
| `libtlb_smmu` core, Soft-TLB, 2-level page tables, `tlb_vmalloc`/`mmap`, CoW fixed-VA window, tiered SD/PSRAM swap | Full Unix shell, PTY multiplexer (`mux.py`), POSIX signals, `fork`/`waitpid`, terminal emulation |
| Pure `ET_REL` (`-fno-pic -r`) build pipeline & ARM/RISC-V relocation appliers from `scl::reloc` | Dual-ISA Core 1 hot-switching (`rv_sup`, `arm_sup`, 1 KB mailbox RPC, `rv_sup_xip`) — build cleanly for one chosen ISA (ARM or RISC-V) per firmware image |
| Chunked 4 KB Flash XIP streaming & power-cut-safe dual-copy directory (`flash_rp2350.cpp`) | 64–76 firmware-embedded seed apps (`seed_apps.h`) — load apps & libs directly from microSD FAT32 |
| `tlb_frames_lend()` / `tlb_frames_return()` elastic SRAM sharing | Fixed 24 KB idle cache-globals reservation (`s_sram_cdata_storage`), fixed per-slot PSRAM window arrays (`FK_LIBUNIT`), and duplicate per-app copies of unmarked `.lib` files |

---

# 3. Minimal System Architecture (`Agy-ShLib`)

`Agy-ShLib` trims the host firmware down to **five main components (about 12,000 lines in total** excluding `libtlb_smmu` and the header-only relocation appliers):

1. **`mem_mgr` (Unified Dynamic Memory Manager):** Owns all free internal SRAM as one dynamic 4 KB-page-backed pool (with elastic TLB frame lending) and seamlessly activates Tier 1 external PSRAM if detected at boot.
2. **`tlb_smmu` (Extended Virtual Data & Isolated Library Globals):** Supplies 32 MB (SRAM-only) or 256 MB (PSRAM-extended) virtual memory per app (`tlb_vmalloc`/`tlb_mmap`), plus the fixed virtual window (`0x61B00000`–`0x61EFFFFF`) that gives single-copy shared libraries isolated per-app writable globals.
3. **`sd_fat_cache` (FAT32 + Sector Cache):** Reads `.elf` and `.lib` files from the main folder of Partition 1 (subfolders are not searched) through a dynamic 4–8 KB sector LRU cache, and shares the card with the raw swap of Partition 2 under one lock (`SIO spinlock 30`). The shell can list and delete files.
4. **`flash_store` (Persistent Single-Copy XIP Store):** Manages QSPI Flash above the tiny kernel (204–248 KB kernel leaves **~3.5 MB** Flash store on a 4 MB Pico 2 — 3.5× larger than UnixMixt's 1 MB store! — or **~15.5 MB** on a 16 MB WeAct board). Stores only two object kinds:
   - **`FK_SHLIB`** — **one single linked copy** per shared library (`.text` + `.rodata` + sorted `.ARM.exidx` + hashed export table + external-import veneer list + 4 KB-aligned `.data`/`.bss` template).
   - **`FK_APP`** — one linked copy per main app (`.text` + `.rodata` + sorted `.ARM.exidx` + export table + initial globals template).
5. **`agy::reloc` (New Bidirectional Single-Copy Loader + Minimal C++ Runtime):** Extends `scl::reloc` with the Unified Hashed Symbol Index, ODR strong/weak resolution, Adaptive SRAM Veneers, and a minimal exported C/C++ runtime (`malloc`/`free`, `operator new`/`delete`, `__cxa_pure_virtual`, `__cxa_atexit`, `__cxa_guard_*`, optional EHABI/DWARF unwinder, `tlb_*`, `printf`).

> **Why Flash headroom jumps 3.5× on a 4 MB Pico 2.**
> Dropping the 64 embedded seed files, dual-ISA supervisors (`rv_sup_xip`), and Unix shell shrinks the firmware image from ~1.0–3.0 MB down to **about 204 KB (ARM) or 246 KB (RISC-V)**, opening **~3.5 MB** of persistent QSPI Flash store even on the cheapest standard 4 MB Raspberry Pi Pico 2!

---

# 4. The New Loader (`agy::reloc`): Single-Copy Shared Libs & All-to-All External Symbols

This section details the core technical design that satisfies **all three constraints simultaneously**:

1. Build with **only relocation** (`ET_REL`, `-fno-pic -r`, no GOT/PLT).
2. Load every shared library **one time, in one place** (one Flash XIP extent).
3. Allow **every app and every shared library to use external symbols of each other** — including reciprocal C++ virtual classes.

![agy::reloc single-copy loading pipeline and Adaptive SRAM Veneers](../../docs/figures/agy_shared_lib/02_single_copy_loader_pipeline.svg){width=100%}

## 4.1 Pure Relocation Build Rules (Apps & Shared Libraries)

Both apps and shared libraries use the exact `-fno-pic -r` partial-link toolchain already proven in `mmu-pico2-smp-8.x` — no `-fPIC`, no `-shared`, no host post-processor:

| Target | Required Compiler & Partial-Link Flags | Post-Link Step |
|---|---|---|
| **ARM Cortex-M33** | `-mcpu=cortex-m33 -mthumb -mfloat-abi=hard -mfpu=fpv5-sp-d16 -mlong-calls -Os -ffreestanding -nostdlib -fno-pic -r -Wl,--force-group-allocation -T agy-shlib/ld/agy_et_rel.ld` | `objcopy --strip-unneeded -R .comment -R .ARM.attributes` |
| **RISC-V Hazard3** | `-march=rv32imc_zicsr_zifencei_zba_zbb_zbs -mabi=ilp32 -mcmodel=medany -mno-relax -msmall-data-limit=0 -Os -ffreestanding -nostdlib -fno-pic -r -Wl,--force-group-allocation -T agy-shlib/ld/agy_et_rel.ld` | `objcopy --strip-unneeded -R .comment -R .riscv.attributes` |
| **C++ Virtuals (lean)** | `-std=gnu++20 -fno-exceptions -fno-rtti -fno-threadsafe-statics` (minimal footprint; vtables & virtual dispatch work in full) | Same; use `-fexceptions -frtti` instead if exceptions/RTTI are wanted (on RISC-V, leave out `-fno-unwind-tables`) |

- **The standard C++ library** is one more shared library, `libcxx-{arm,riscv}.lib`, which `agy-shlib/libcxx/mk_libcxx.py` takes from the compiler's `libstdc++`, `libc` and `libm` (list: `symbols.txt`). It never has a second copy of what the firmware exports. Modules that use it are built without `-ffreestanding`. Each app has its own heap (`core/app_heap.*`), which the loader gives back with the app. Rules: `readme-agy-shared.md`, section 8.1.
- **`std::thread`, `std::mutex`, `std::condition_variable`, `std::call_once`**: the same header folder gives the compiler's headers a thread interface over the `agy_*` functions; what they expect from a library with threads is in `libcxx/glue.cpp`. Each object holds a handle; the kernel's part is in the SRAM. `run_loaded_app` waits for the detached threads of an app before it destroys its static objects.
- **`std::atomic::wait`, `std::counting_semaphore`, `std::latch`, `std::barrier`, `std::jthread`**: one list of waiting threads for all modules, in `core/wait_list.cpp`, with the address of the variable as the key. Semaphore, latch, barrier and stop token have their own headers in `libcxx/include`: they count with `agy_count_add`, so they work in the PSRAM too.
- **`std::future`, `std::async`, `thread_local`**: `future.cc` and `emutls.cc` of the stdc++ package in `agy-shlib/stdcpp`, unchanged. What they need is in `libcxx/tls.cpp`: a record for each thread. The firmware keeps one pointer for each thread (`agy_thread_set_data`) and calls its end function when the thread ends, or after `main`.
- **Exceptions between threads** (`std::exception_ptr`): the firmware exports the functions of `libsupc++`. On RISC-V it links the version with atomic instructions, because two cores can count the users of one exception. An exception is therefore in the SRAM; four places are kept for when the SRAM is full.
- **`std::shared_ptr`** between threads: `agy-shlib/libcxx/include` comes before the compiler's headers and tells them that there are threads. Each change of a counter is a call of the firmware (`agy_count_add`, `agy_count_cas` in `core/atomic_rt.*`): the processor's instructions in the SRAM and in virtual memory, the lock of both cores in the PSRAM.
- **`std::atomic`** in modules: what the compiler does not do inline is a call to the firmware (`core/atomic_rt.*`). On ARM, `tlb_mpu_install()` marks the SRAM shareable, or the inline `LDREX`/`STREX` of one core would not see the other core. Limits: `cpp-agy.md`, section 5.6.
- **`-mlong-calls` (ARM)** ensures every cross-module call compiles to a 32-bit `R_ARM_ABS32` literal load + `blx` (or `MOVW`/`MOVT`), reaching freely between Flash (`0x10xxxxxx`), SRAM veneers (`0x20xxxxxx`), and VRAM (`0x61xxxxxx`).
- **`-mcmodel=medany -mno-relax` (RISC-V)** ensures every cross-module reference uses `auipc` + `addi`/`jalr` (±2 GB range) without linker relaxation.
- **Apps** use `-fdata-sections -T agy-shlib/ld/agy_app_rel.ld` instead of `agy_et_rel.ld`, so that each variable and type record is alone in its section and a library can use it.
- **`agy_et_rel.ld` + `--force-group-allocation`** collapses C++ COMDAT/template sections; the tables of a load have the size that the file needs.

## 4.2 Upgrade 1: Unified Hashed Symbol Index & C++ ODR Rules

Unlike `scl::reloc` (which scans `.symtab` linearly per external relocation and ignores `STB_WEAK`), `agy::reloc` builds a compact open-addressed **Symbol Index (`sym_index`)** in temporary dynamic SRAM before applying any relocation:

```cpp
namespace agy::reloc {

class sym_index {
public:
    enum class bind_t : uint8_t { global = 1, weak = 2, veneer = 3 };
    status insert(std::string_view name, uint32_t addr, bind_t bind,
                  bool allow_override = false) noexcept;
    bool   find(std::string_view name, uint32_t& out_addr,
                bind_t* out_bind = nullptr) const noexcept;
private:
    struct slot_t {
        uint32_t hash;      // FNV-1a hash of the mangled name
        uint32_t addr;      // Final run address (Thumb bit 0 preserved on ARM!)
        uint32_t hash2;     // Another hash: with the length, enough to know the name
        uint16_t name_len;
        uint8_t  bind;      // global > weak; veneer = late-bound app import
        uint8_t  used;
    };
    // ...
};

} // namespace agy::reloc
```

**Insertion & Precedence Rules (Pass 1 — $O(S)$ total across all modules):**

1. **Runtime exports** (OS C/C++ runtime, `tlb_*`, `malloc`/`new`, `__cxa_pure_virtual`, `printf`) are inserted as `bind_t::global`.
2. **Already-loaded `FK_SHLIB` Flash export tables** are inserted directly from Flash XIP (zero SD reads!).
3. **Current link set's defined symbols** (`shndx != SHN_UNDEF` and `ELF32_ST_BIND(st_info) != STB_LOCAL`) are inserted:
   - `STB_GLOBAL` vs. existing `STB_WEAK` → **strong overwrites weak** (key-function vtable/RTTI wins).
   - `STB_GLOBAL` vs. existing `STB_GLOBAL` → returns `status::duplicate_symbol` (unless the caller sets `allow_override`).
   - `STB_WEAK` vs. existing `STB_GLOBAL` or `STB_WEAK` → **keep existing canonical address** (guarantees single-vtable and single-`_ZTI` pointer identity across all modules!).
4. **Lookup (Pass 2 — $O(1)$ average, 1–2 probes):** Every relocation in `.text`, `.rodata` (vtables!), `.data`, and `.init_array` queries `sym_index::find(name)` in constant time.

## 4.3 Upgrade 2: Single-Copy Shared Library Placement (`FK_SHLIB`)

Every `.lib` file on the SD card is treated as a **single-copy shared library** by default (no opt-in `.unix_share` pragma required, and no per-app duplication):

1. **One Flash XIP Code Extent (`code_run`):** `agy::reloc` measures the library (one library per `FK_SHLIB` extent; its dependencies are linked first) and streams `.text`, `.rodata` (including all C++ vtables `_ZTV*`), sorted `.ARM.exidx`, and a **compact sorted/hashed export table** into one permanent 4 KB-aligned Flash extent.
2. **One Fixed Virtual Data Address (`VA_data_k`):** Writable sections (`.data`, `.bss`, `.init_array`, `.fini_array`) are relocated once to a unique page-aligned address in `0x61B01000`–`0x61EFFFFF` (the `tlb-smmu` fixed shared-lib window), and their initial image is saved as a read-only 4 KB-aligned template inside the same `FK_SHLIB` extent.
3. **Per-App Isolation via CoW:** When any app (`app_alpha` with ASID 1, `app_beta` with ASID 2) attaches to `Lib_k`, the loader maps `VA_data_k` with `TLB_MAP_FIXED | TLB_MAP_PRIVATE | TLB_MAP_DIRECT | TLB_MAP_LIB` from the Flash template. Each app sees its own fresh, isolated `.data`/`.bss` pages in 4 KB SRAM frames — while executing the **exact same Flash XIP instructions**!

> **Crucial C++ Speed Insight — Zero Soft-TLB Traps for C++ Object State!**
> In C++, only *file-scope static/global* variables of a library live at `VA_data_k` (`0x61B01000+`, ~2.1 µs Soft-TLB hit). Every **class instance (`this`)** allocated by an app on its stack or SRAM heap lives in **physical SRAM (`0x20xxxxxx`)**! Therefore, when a single-copy Flash XIP library method reads or writes `this->field_`, it accesses physical SRAM directly at **full 250 MHz speed with zero Soft-TLB traps**.

## 4.4 Upgrade 3: All-to-All External Symbols via Adaptive SRAM Veneers

Now consider the hardest case in single-copy relocation: **Library `Lib` is linked ONCE in Flash, yet `Lib` imports external symbols implemented by the Main App** (for example: a split C++ class method `dsp::Pipeline::app_bias()`, or an app-owned virtual base class constructor/method `app::IHostService::log_tag()` referenced by `Lib`'s subclass vtable `_ZTV10DspMonitor`). If `app_alpha` and `app_beta` both use the **same single Flash copy** of `Lib`, `Lib`'s Flash code and `.rodata` vtable cannot hardcode `app_alpha`'s address!

**Solution: Adaptive SRAM Import Veneers (Zero PIC, Zero GOT/PLT, Zero Flash Rewrites)**

When `agy::reloc` links `Lib` into Flash once and encounters an undefined symbol `U` that is **neither** in the OS runtime **nor** in any `.lib` file on the SD card (or that the app has, when the arguments name libraries and none of those has it):

1. **Classify as a late-bound external symbol:** Instead of failing or forcing `Lib` to be re-linked inside every app, `agy::reloc` gives the name a **veneer slot `k`** (recorded in the import table of the `FK_SHLIB` copy, `flash_import_rec`: `{ hash, veneer_slot, name_off }`). Libraries that import the same name share the slot, and it is used again when no library needs it any more.
2. **Assign a Fixed Executable SRAM Veneer Address (`V_k = sram_veneer_base + k * 16`):** `agy::reloc` resolves `U` to `V_k | 1` (ARM Thumb) or `V_k` (RV32) and patches `Lib`'s Flash `.text` and `.rodata` vtable slots **once and for all**!
3. **Bind at App Launch (in SRAM — takes < 1 µs, zero Flash writes!):** When `app_alpha` (or `app_beta`) starts and attaches to `Lib`, the loader looks up every imported name in `app_alpha`'s Flash export table, records the resolved address in `app_alpha`'s per-process slot table (`0x61B00000 + k*4` in `app_alpha`'s ASID space), and configures `sram_veneers[k]` in **one of two automatic modes**:

### Mode A — Single-App Fast Path (Default when 1 app is active or all active apps share target)

The loader writes all four words of a slot once. Between the two modes it changes **only the first word**:

| ISA | Word 0 in Mode A | Words 1 to 3, the same in both modes | Cost & ABI Safety |
|---|---|---|---|
| **ARM Cortex-M33** | `ldr.w pc, [pc, #4]` | `ldr.w pc, [r12]` ; `.word target` ; `.word 0x61B00000 + k*4` | **~12 ns, 0 traps.** Clobbers **no** register: `r0–r12`, `s0–s15`, `sp`, `lr` and the stack arguments stay. |
| **RISC-V Hazard3** | `lui t0, %hi(&target_word[k])` | `lw t0, %lo(...)(t0)` ; `jalr x0, 0(t0)` ; `nop` | **A few cycles, 0 traps.** Uses only the scratch register `t0`. |

### Mode B — Concurrent Multi-App Path (2+ apps running simultaneously with different targets for slot `k`)

| ISA | Word 0 in Mode B | What happens | Cost & ABI Safety |
|---|---|---|---|
| **ARM Cortex-M33** | `ldr.w r12, [pc, #8]` | `r12` = `0x61B00000 + k*4`; word 1 jumps to the address that is stored there for the app that runs | **~2.1 µs (1 Soft-TLB hit per `Lib→App` call), 0 Flash writes.** Clobbers only the scratch register `r12` (`IP`). |
| **RISC-V Hazard3** | `lui t0, %hi(0x61B00000 + k*4)` | Word 1 loads the address for the app that runs, word 2 jumps | **~2.1 µs, 0 Flash writes.** Uses only the scratch register `t0`. |

**Why only one word.** While the loader changes a slot, the other core may be inside it. A 32-bit word that is aligned is read whole, so the other core sees the old first word or the new one, and both lead to a right target. When a slot was changed in several writes, a core could run a mixture of both.

- Before a slot goes to Mode B, the addresses for each app are already in the table.
- Before it goes back to Mode A, the word with the target is written first, and then, after a barrier (`DSB`, `ISB` / `fence`), word 0.
- **RISC-V:** the target of Mode A is not in the slot. It is in a table of one word for each slot (512 × 4 = 2 KB of SRAM, at a 4 KB boundary), so that `lw` has the same low 12 bits in both modes, and only `lui` changes.
- The board test checks it: core 1 calls through a slot without a pause while core 0 starts and ends a second app 20 times.

> **Why this works seamlessly for C++ vtables (`_ZTV*`)!**
> Because `V_k` is a real executable function address (with bit 0 = 1 on Thumb), storing `V_k` inside a single-copy Flash library's `.rodata` vtable means a virtual call `obj->base_method()` loads `V_k` from the vtable and jumps directly into `sram_veneers[k]`, which tail-jumps straight to the active app's implementation with `this` (`r0`/`a0`) and all parameters untouched!

### Scaling to Many Apps (`App_1 .. App_N`) Sharing One Library Copy

Because every shared library is loaded **one time in one Flash extent (`FK_SHLIB`)** and shared by **many apps** both sequentially and concurrently, `agy::reloc` enforces four lightweight lifecycle invariants:

1. **Zero re-linking for Apps 2..N:** When `App_1` loads `libdsp-arm.lib`, it links once into Flash (`0x10082000`). When `App_2`, `App_3`, ..., `App_N` launch (either later or simultaneously), they attach to the same copy: no relocation and no Flash writes. A library no running app uses is read once from the card to check its CRC-32; one in use is not read at all.
2. **Automatic Mode A ↔ Mode B veneer transitions:** `shlib_handle::refcount` tracks active attached apps. At `refcount == 1`, veneers run in **Mode A** (~12 ns direct jump). As soon as a second concurrent app (`refcount >= 2`) binds a different target for slot `k`, the loader switches `sram_veneers[k]` to **Mode B** (per-ASID `0x61B00000 + k*4`) with one 32-bit write — without pausing running threads or modifying Flash. When concurrency drops back to 1, slots collapse back to Mode A.
3. **Partial-subset / guarded binding for unrelated apps:** If `App_3` uses `libdsp`'s `IFilter` API without implementing `app::IHostService` (needed only by `DspMonitor`), `agy::reloc` binds `App_3`'s unused veneer entries to a safe `__agy_unresolved_trap` stub instead of failing load. Thus many different apps with different subsets of callbacks can safely share the **exact same single library image**.
4. **Small SRAM footprint:** The per-ASID table (one 4 KB VRAM page) has room for 1,024 slots; the firmware keeps 512 veneers (`kMaxVeneerSlots`) in one fixed 8 KB SRAM block (RISC-V: and 2 KB for the targets), whose address is part of `runtime_abi_id()`. When all apps exit (`refcount == 0`), `FK_SHLIB` remains in the Flash for reuse, also after a restart.

### When a Linked Copy Is Used Again, and When It Is Linked Again

A copy in the Flash holds absolute addresses, so it may be used again only if everything it points to is still in the same place:

| What changed | How the loader sees it | What happens |
|---|---|---|
| The firmware | `runtime_abi_id()`: a hash of the name and address of every exported function, the trap address and the veneer base, kept as `build_id` | Every library and app is linked again at its next start |
| A `.lib` or `.elf` on the card | File size and CRC-32 | That file is linked again |
| A dependency of a library | `dep_extent[]` and `dep_gen[]` in `flash_obj_header` (`kObjMagic` = `"AGY6"`) | The library that uses it is linked again too; of libraries that need each other, all of them |
| The place of an app's globals in the SRAM (the same app twice at once) | `share_va` in `flash_dir_entry` | One linked copy for each place; a copy that runs is never replaced; up to 2 idle ones stay |
| The size of an app's variable that a library uses | `data_map_bytes[]` in `flash_obj_header` | A larger one gets new pages, and the library is linked again, if no app uses it |
| A library while an app uses it | `refcount > 0` | The copy in use stays until the last app ends |

The loader looks at all `.lib` files of the ISA on the card.

### Complete Cross-Module Symbol Direction Summary

| Call / Reference Direction | Resolution Mechanism in `agy::reloc` | Library Duplicated? | Runtime Overhead |
|---|---|---|---|
| **App → Shared Lib** (function, ctor, method, vtable) | Direct absolute relocation to `FK_SHLIB` Flash XIP | **No (1 copy)** | **0 ns (native XIP)** |
| **Lib A → Lib B** | Direct absolute relocation between `FK_SHLIB` extents | **No (1 copy)** | **0 ns (native XIP)** |
| **Lib A ↔ Lib B** (cyclic, up to 16) | Linked as a group: `link_group()` gives each its extent and share VA and writes its exports (`link_step::plan`), then links each against the others (`link_step::finish`), and commits them with one write of the directory. Functions, data and RTTI are direct addresses | **No (1 copy)** | **0 ns (native XIP)**; data as any variable of a library |
| **Lib → App via C++ virtual override** (App subclasses Lib's class) | Standard C++ `vptr` dispatch into App's Flash XIP vtable | **No (1 copy)** | **0 ns (native XIP)** |
| **Lib → App direct call / split class method / App base class** | **Adaptive SRAM Veneer** (`sram_veneers[k]`) bound on app launch | **No (1 copy)** | **~12 ns** (1 app) / **~2.1 µs** (concurrent) |
| **App A ↔ App B** (optional resident service app) | Registered in Unified Symbol Index (`FK_APP` exports); bound via direct reloc or veneer | **No** | **0 ns / ~12 ns** |
| **Lib → App data global / App RTTI** (`extern int app_var;`, `_ZTI7AppBase`) | **Per-ASID `tlb-smmu` data page** (one or more pages counted down from `share_va_end`, `kImportIsData`, up to 128 slots / 32 per app, 256 pages for all together; apps compiled with `-fdata-sections -T agy_app_rel.ld`). Unsplit objects are cleanly refused with `status::data_import` + `last_symbol()`. | **No (1 copy)** | **~2 µs** (software MMU page access; full per-ASID isolation) |

## 4.5 Clean `agy::reloc` Public C++ API

The main parts of `loader/agy_reloc.hpp` (every call returns a `status`, nothing is thrown):

```cpp
namespace agy::reloc {

struct shlib_handle {
    name_key         key;
    uint16_t         machine;
    uint16_t         refcount;       // Running apps that use this copy
    uint32_t         extent_off;     // Offset in the Flash store
    uint32_t         generation;
    const flash_obj_header* hdr;     // In the Flash: addresses, exports, imports, libraries
    link_work*       work;           // Instead of hdr, while the library is being linked
    uint32_t         epoch;          // Load during which it was last checked
    bool             in_use, linking;
    // ... its place in the search for libraries that need each other
};

struct app_instance {
    char             name[kNameMax]; // 64: up to 63 characters
    uint16_t         machine, asid_slot;
    uint32_t         extent_off;
    const flash_obj_header* hdr;     // In the Flash, pinned while the app runs
    void*            sram_globals;   // Freed when the app ends
    void*            sram_heap;
    void*            sram_stack;
    shlib_handle*    libs[kMaxAttachedLibs];
    uint32_t         nlibs;
    uint32_t*        targets;        // Its address for each function slot
    uint32_t         ntargets;
    void*            tlb_space;      // Private ASID: VRAM data + CoW library globals
    bool             active, cache_hit;
};

class loader_engine {
public:
    bool   init(const loader_config& cfg) noexcept;
    status ensure_shlib(const char* lib_name, shlib_handle*& out) noexcept;
    status load_app(const char* app_name, app_instance*& out,
                    uint32_t heap_bytes = 8192u, uint32_t stack_bytes = 8192u,
                    int argc = 0, const char* const* argv = nullptr) noexcept;
    void   unload_app(app_instance* app) noexcept;  // Libraries stay in the Flash
    const char*  last_symbol() const noexcept;      // Symbol of a data_import error
    loader_stats stats() const noexcept;
    // ...
};

} // namespace agy::reloc
```

Limits: 16 apps at a time, 32 libraries per app (64 in use, 16 deep), 512 function veneers, 128 Lib→App data/RTTI slots (32 per app, 256 pages of 4 KB together), 48 threads of apps, names of 63 characters. No fixed limit for the sections of a file and the `.lib` files on the card. Slots are used again (`reclaim_slots()`).

**The search for libraries** (`lib_defines()`): to open a file is to read all of it, for its CRC-32. So the first time a file is read, the loader keeps a Bloom filter of the names that it defines (1 byte for each, for one load), and opens it again only if the filter says yes. `load_app(..., argc, argv)` puts the libraries named in the arguments first (`listed_first()`). If none of them has a name that the app itself defines as a non-weak symbol, the app is taken and the other files are not read. What the search used is freed before the variables of the app get their address, which is part of the key of the linked copy.

---

# 5. Concrete Reciprocal C++ Virtual-Class Example (Lib ↔ App)

This complete example demonstrates **every direction of cross-module C++ virtual dispatch and external symbol sharing** using **one single Flash copy** of `libdsp-arm.lib` shared by **two independent main apps** (`app_alpha-arm.elf` and `app_beta-arm.elf`), while also using **`tlb-smmu`** to process a **2 MB floating-point signal buffer** that is nearly 4× larger than the Pico 2's entire 520 KB SRAM!

![Reciprocal C++ virtual classes across one single-copy shared library and two main apps](../../docs/figures/agy_shared_lib/03_bidirectional_cpp_virtual.svg){width=100%}

## 5.1 Shared Interface Header (`dsp_iface.hpp`)

```cpp
#pragma once
#include <cstddef>
#include <cstdint>

// ── Direction 1: App-owned virtual base class (subclassed by libdsp!) ──
namespace app {
class IHostService {
public:
    virtual ~IHostService();                  // Key function: defined in APP
    virtual const char* log_tag() const;      // Default impl: defined in APP
    virtual void on_batch(float avg) = 0;     // Overridden by LIB (DspMonitor)
};
} // namespace app

// ── Direction 2: Lib-owned virtual classes (subclassed & extended by App!) ──
namespace dsp {
class IFilter {
public:
    virtual ~IFilter();                       // Key function: defined in LIB
    virtual float gain() const;               // Default impl: defined in LIB
    virtual float process(float x) = 0;       // Overridden by APP (Alpha/BetaFilter)
};

class Pipeline {
public:
    virtual ~Pipeline();                      // Key function: defined in LIB
    virtual float app_bias() const;           // SPLIT METHOD: declared here, DEFINED IN APP!
    float run(IFilter* filter, float* vram_buf, std::size_t count);
};

// Factory exported by libdsp: returns a lib-implemented subclass of app::IHostService!
app::IHostService* create_dsp_monitor(uint32_t channel);
void               destroy_dsp_monitor(app::IHostService* mon);
uint32_t           dsp_batch_counter();       // Reads libdsp's per-app CoW global
} // namespace dsp
```

## 5.2 Shared Library (`libdsp.cpp` → `libdsp-arm.lib`, Loaded ONCE in Flash)

```cpp
#include "dsp_iface.hpp"
#include <cstdio>

namespace dsp {

// Library-wide global -> lives at fixed VA 0x61B01000 (CoW isolated per App ASID!)
static uint32_t g_batches_done = 0;

IFilter::~IFilter() = default;                // Key fn -> emits _ZTVN3dsp7IFilterE in libdsp
float IFilter::gain() const { return 2.0f; }  // Exported to App subclasses

Pipeline::~Pipeline() = default;              // Key fn -> emits _ZTVN3dsp8PipelineE in libdsp
// Note: Pipeline::app_bias() is NOT defined here!
// _ZTVN3dsp8PipelineE contains an R_ARM_ABS32 reloc for UND _ZNK3dsp8Pipeline8app_biasEv
// -> agy::reloc binds it ONCE to SRAM Veneer #0!

float Pipeline::run(IFilter* filter, float* vram_buf, std::size_t count) {
    const float bias = this->app_bias();      // Calls APP via SRAM Veneer #0!
    double acc = 0.0;
    for (std::size_t i = 0; i < count; ++i) {
        // vram_buf lives in 0x60000000+ (tlb-smmu extended data!)
        // filter->process() dispatches via vptr straight into APP's Flash XIP (0 traps!)
        float y = filter->process(vram_buf[i]) + bias;
        vram_buf[i] = y;
        acc += y;
    }
    ++g_batches_done;                         // Per-app CoW global @ 0x61B01000
    return static_cast<float>(acc / static_cast<double>(count));
}

// ── Reciprocal: Lib subclasses APP's virtual base class app::IHostService! ──
class DspMonitor final : public app::IHostService {
public:
    explicit DspMonitor(uint32_t ch) : channel_(ch), seen_(0) {} // Base ctor is inline
    ~DspMonitor() override = default;                            // -> Veneer #1 (D2)

    void on_batch(float avg) override {
        ++seen_;
        // Calls APP's inherited virtual method log_tag() via Veneer #2!
        std::printf("[%s] DspMonitor(ch=%lu, #%lu) avg=%.2f\n",
                    this->log_tag(), (unsigned long)channel_,
                    (unsigned long)seen_, avg);
    }
private:
    uint32_t channel_;   // Lives in physical SRAM heap (0 Soft-TLB traps!)
    uint32_t seen_;
};

app::IHostService* create_dsp_monitor(uint32_t ch) { return new DspMonitor(ch); }
void destroy_dsp_monitor(app::IHostService* m)     { delete m; }
uint32_t dsp_batch_counter()                       { return g_batches_done; }

} // namespace dsp
```

## 5.3 Main App 1 (`app_alpha.cpp` → `app_alpha-arm.elf`)

```cpp
#include "dsp_iface.hpp"
#include <tlb_smmu/posix.h>
#include <cstdio>

// 1. App defines its own virtual base class (used & subclassed by libdsp!)
namespace app {
IHostService::~IHostService() = default;         // Key fn -> _ZTV in app_alpha
const char* IHostService::log_tag() const { return "ALPHA"; }
} // namespace app

// 2. App implements libdsp's split virtual method!
namespace dsp {
float Pipeline::app_bias() const { return 1.5f; }
} // namespace dsp

// 3. App subclasses libdsp's virtual base class dsp::IFilter!
class AlphaFilter final : public dsp::IFilter {
public:
    explicit AlphaFilter(float s) : scale_(s) {}
    float process(float x) override {
        return x * scale_ * this->gain();             // Calls libdsp's IFilter::gain() directly!
    }
private:
    float scale_;                                     // Lives on App's SRAM stack (0 traps!)
};

int main() {
    // Allocate a 2 MB float buffer in tlb-smmu VRAM (524,288 floats > 520 KB SRAM!)
    constexpr std::size_t N = 524288;
    float* sig = static_cast<float*>(tlb_vmalloc(N * sizeof(float)));
    for (std::size_t i = 0; i < N; ++i) sig[i] = 1.0f;

    AlphaFilter   flt(3.0f);          // App subclass of Lib class
    dsp::Pipeline pipe;               // Lib class with App-implemented app_bias()
    float avg = pipe.run(&flt, sig, N); // 1.0 * 3.0 * 2.0 + 1.5 = 7.50

    // Reciprocal: App receives Lib's subclass of App's virtual base class!
    app::IHostService* mon = dsp::create_dsp_monitor(1);
    mon->on_batch(avg);               // Prints: [ALPHA] DspMonitor(ch=1, #1) avg=7.50
    dsp::destroy_dsp_monitor(mon);

    std::printf("ALPHA batches=%lu\n", (unsigned long)dsp::dsp_batch_counter()); // 1
    tlb_vfree(sig);
    return 0;
}
```

**Main App 2 (`app_beta.cpp` → `app_beta-arm.elf`)** is structurally identical except it defines `log_tag() { return "BETA"; }`, `Pipeline::app_bias() { return -2.0f; }`, and `BetaFilter` (`scale = 0.5f`). When `app_beta` runs (sequentially OR concurrently alongside `app_alpha`!), **`libdsp-arm.lib` is NOT re-linked and NOT copied again**:

- `app_beta` executes the **exact same Flash XIP instructions at `0x10082000`**,
- `app_beta` binds its own targets into SRAM Veneers `#0..#2` (switching automatically to Mode B per-ASID dispatch if `app_alpha` is still running),
- `app_beta` sees its own private `g_batches_done == 1` at `0x61B01000` (ASID 2) while `app_alpha` sees its own `g_batches_done == 1` (ASID 1),
- Output from `app_beta`: `[BETA] DspMonitor(ch=2, #1) avg=-1.00` and `BETA batches=1`.

> **The example in `agy-shlib/examples/`** is the same program with a smaller buffer: 4,096 samples (16 KB), allocated with `agy_vmalloc()`. The addresses in this section are examples.

## 5.4 Exact Symbol & Relocation Trace (Itanium C++ ABI, ARM Cortex-M33)

| Module | Symbol (Itanium ABI Mangled) | ELF Kind | Reloc Type | How `agy::reloc` Resolves It |
|---|---|---|---|---|
| `libdsp-arm.lib` | `_ZTVN3dsp7IFilterE` | Export (`V`/`R`) | internal | Placed once in `FK_SHLIB` `.rodata` (`0x10082xxx`) |
| `libdsp-arm.lib` | `_ZNK3dsp8Pipeline8app_biasEv` | **Import (`U`)** | `R_ARM_ABS32` (in `_ZTVN3dsp8PipelineE` + `.text`) | Assigned **SRAM Veneer #0** (`0x20008001`); patched to `app_alpha` or `app_beta` at launch |
| `libdsp-arm.lib` | `_ZN3app12IHostServiceD2Ev` | **Import (`U`)** | `R_ARM_ABS32` (in the `DspMonitor` destructor) | Assigned **SRAM Veneer #1** (`0x20008011`); the base constructor is inline, so it needs none |
| `libdsp-arm.lib` | `_ZNK3app12IHostService7log_tagEv` | **Import (`U`)** | `R_ARM_ABS32` (in `_ZTVN3dsp10DspMonitorE`) | Assigned **SRAM Veneer #2** (`0x20008021`) — vtable points to veneer! |
| `libdsp-arm.lib` | `g_batches_done` | Local (`.bss`) | `R_ARM_ABS32` | Relocated once to fixed VA **`0x61B01000`** (CoW per ASID) |
| `app_alpha-arm.elf` | `_ZNK3dsp7IFilter4gainEv` | **Import (`U`)** | `R_ARM_ABS32` (in `_ZTV11AlphaFilter` + `.text`) | Direct Flash XIP address inside **`libdsp`** (`0x10082xxx`) — **0 traps, 0 veneer!** |
| `app_alpha-arm.elf` | `_ZN3dsp8Pipeline3runEPNS_7IFilterEPfj` | **Import (`U`)** | `R_ARM_ABS32` | Direct Flash XIP address inside **`libdsp`** (`0x10082xxx`) |
| `app_alpha-arm.elf` | `_ZN3dsp18create_dsp_monitorEm` | **Import (`U`)** | `R_ARM_ABS32` | Direct Flash XIP address inside **`libdsp`** (`0x10082xxx`) |
| `app_alpha-arm.elf` | `_ZTV11AlphaFilter` | Local (`.rodata`) | `R_ARM_ABS32` | Points to `AlphaFilter::process` (App Flash) and `IFilter::gain` (Lib Flash) |

## 5.5 Exact Build Commands (Relocation Only)

CMake builds the examples with the firmware. By hand, from the main folder of the repository:

```sh
export PATH="$PWD/xpacks/.bin:$PATH"
EX=agy-shlib/examples
ARM_FLAGS="-mcpu=cortex-m33 -mthumb -mfloat-abi=hard -mfpu=fpv5-sp-d16 -mlong-calls \
  -Os -ffreestanding -nostdlib -fno-pic -std=gnu++20 -fno-exceptions -fno-rtti \
  -fno-threadsafe-statics -r -Wl,--force-group-allocation -I $EX"
LIB="-T agy-shlib/ld/agy_et_rel.ld"
APP="-fdata-sections -T agy-shlib/ld/agy_app_rel.ld"   # each variable alone in its section
STRIP="--strip-unneeded -R .comment -R .ARM.attributes"

# 1. The library: no crt0
arm-none-eabi-g++ $ARM_FLAGS $LIB $EX/libdsp.cpp -o libdsp.full
arm-none-eabi-objcopy $STRIP libdsp.full libdsp-arm.lib

# 2. The apps, each on its own: no -ldsp, the library is found by its symbols
for a in app_alpha app_beta; do
  arm-none-eabi-g++ $ARM_FLAGS $APP -x c++ $EX/crt0_agy.c $EX/$a.cpp -o $a.full
  arm-none-eabi-objcopy $STRIP $a.full $a-arm.elf
done
```

Copy `libdsp-arm.lib`, `app_alpha-arm.elf`, and `app_beta-arm.elf` onto the microSD FAT32 partition — no firmware reflash is ever needed to add, update, or swap apps or shared libraries!

---

# 6. Extended Data Usage with `tlb-smmu`

`Agy-ShLib` uses `libtlb_smmu` as its virtual data engine. Three small changes were made for it on this branch: the shared-library window follows the size of the virtual memory (`TLB_LIB_FIXED_BASE`), the SRAM is marked shareable between the cores on ARM (`shared_base`), and an `LDREX` or `lr.w` reservation belongs to one thread (`tlb_excl_set_l`).

- **Virtual Address Space Layout:**
  - **Base Pico 2 (no PSRAM, 32 MB window):** `0x60000000`–`0x61AFFFFF` (27 MB per-app extended data via `tlb_vmalloc`/`tlb_mmap`/`.vram_bss`) + `0x61B00000`–`0x61EFFFFF` (4 MB fixed shared-lib CoW globals & per-ASID veneer table at `0x61B00000`) + `0x61F00000`–`0x61FFFFFF` (1 MB optional global SHM, ASID 0).
  - **PSRAM-Extended RP2350B (256 MB window):** `0x60000000`–`0x6EFFFFFF` (240 MB per-app extended data!) + `0x6F000000`–`0x6FEFFFFF` (15 MB fixed shared-lib window) + `0x6FF00000`–`0x6FFFFFFF` (1 MB global SHM).
- **Zero-IPI SMP Safety:** Each core maintains its own 32-entry 2-way ASID-tagged Soft-TLB in SRAM; page-table updates and cross-core invalidations run under RP2350 hardware `SIO spinlock 31`.
- **Practical Usage Pattern for Apps & Libraries:**
  - Keep **stacks, control structs, C++ object headers (`this`), and hot loop accumulators** in physical SRAM (`new` / `malloc` / stack) → **nanosecond native access, 0 traps**.
  - Place **large arrays, images, DSP buffers, lookup matrices, and datasets (> 8 KB)** in VRAM via `tlb_vmalloc()` / `tlb_mmap()` (`new` does this by itself from 8 KB up) → transparent access up to tens/hundreds of megabytes, with automatic 4 KB guard pages catching buffer overflows.
  - Use `tlb_madvise(ptr, len, TLB_MADV_DONTNEED)` after finishing a large scratch buffer to release SRAM frames and swap slots immediately with zero write-back I/O.

---

# 7. Five-Layer Caching Architecture for Speed-Up

Because microSD (SPI0) reads take milliseconds and Flash programming takes ~81 ms per 4 KB sector, `Agy-ShLib` places a minimal, targeted cache in front of every slow boundary:

![Five-layer caching hierarchy in Agy-ShLib](../../docs/figures/agy_shared_lib/05_five_cache_hierarchy.svg){width=100%}

| Cache | Location & Size | What It Accelerates | Measured / Expected Impact |
|---|---|---|---|
| **C1. Hardware QMI XIP Cache** | On-chip RP2350, 16 KB | Flash XIP instructions, `.rodata` C++ vtables, and PSRAM reads | ~4–8 ns hit; keeps Flash XIP execution within ~3.5% of SRAM speed (verified by `bigcpp` in `docs/big_code_and_data.md`). |
| **C2. Per-Core Software TLB** | SRAM, 32 entries × 2 cores (ASID-tagged) | Extended VRAM data accesses & single-copy lib globals | Cuts translation from ~4 µs (2-level page walk) to **~2.1 µs**; context switches never flush the TLB. |
| **C3. Unified Symbol Index + Flash Export Tables + Persistent SD Symbol DB** | Temp dynamic SRAM hash table (link time) + persistent Flash hash arrays (`FK_SHLIB`) + per-ISA Mini-LSM SD index (`SYMA_*.IDX` / `SYMR_*.IDX`) | External symbol resolution & cold library discovery during `agy::reloc` linking | Replaces $O(R \cdot M \cdot S)$ linear ELF file scans with **$O(1)$ hash probes** and $O(\log N)$ SD fallback lookups — cutting cold-load SD opens by up to **9.25×** (`app_work`: 37 → 4). See `agy-sym-db.md` / `agy-sym-db.pdf`. |
| **C4. FAT32 Cluster & Sector LRU Cache** | Dynamic SRAM, 4–8 KB (8–16 × 512 B sectors + cluster map) | Reading `.elf`/`.lib` headers, `.symtab`, `.strtab`, and `.rel`/`.rela` streams from SD | Eliminates redundant SPI0 sector fetches and FAT chain walks during discovery and chunked streaming. |
| **C5. Persistent Flash Linked-Image Store + Tiered Swap** | 3.5–15.5 MB Flash (`FK_SHLIB` + `FK_APP`) + optional Tier-1 PSRAM swap | Warm app launches & cold VRAM page evictions | Warm launch verifies SD CRC32 and jumps to XIP in **milliseconds** (zero relinking, zero Flash erase/write). On PSRAM boards, Tier-1 swap (~130 µs DMA) shields microSD (~1.2–2.0 ms) by **10×–15×** and cuts SD wear to near zero. |

> **Eliminating the idle-globals cache penalty:**
> In the existing UnixMixt codebase, every cached app permanently reserves its globals block in a fixed 24 KB SRAM region even while not running. In `Agy-ShLib`, `FK_APP` stores its initial globals template in Flash and allocates its SRAM globals dynamically **only while running** — freeing the SRAM block on exit! (This is possible because `agy::reloc` places an app's own `.data`/`.bss` either at a fixed per-slot/active SRAM base reused across sequential runs or inside the app's private `tlb-smmu` VA range when multiple apps run concurrently.)

---

# 8. Minimal Dynamic SRAM Manager & Seamless PSRAM Extension

## 8.1 Unified Dynamic SRAM Manager (`mem_mgr`, Tier 0)

Instead of carving 520 KB SRAM into five rigid `.bss` arrays at compile time, `Agy-ShLib` initializes one **Unified Dynamic Memory Manager (`mem_mgr`)** right after kernel `.data`/`.bss` and boot stack (about 120 KB on ARM and 144–148 KB on RISC-V without the L2 tables and the bitmap, 12 KB of it the main stack; ~446 KB in UnixMixt):

- **Base Pico 2 (no PSRAM):** After reserving the 48-table L2 pool (96 KB) and 32 KB swap bitmap (which can optionally be trimmed to match the actual SD swap partition size!), **256 KB (ARM) or 228 KB (RISC-V) of contiguous SRAM** enters `mem_mgr` as a single 4 KB-page-granular arena:
  - **Bottom-up allocations (short-lived & variable-size):** App heaps, stacks, C++ objects, Adaptive SRAM Veneer slabs, temporary linker symbol hash table, FAT32 sector cache.
  - **Top-down elastic TLB frames:** `tlb-smmu` owns a guaranteed **floor of 16 frames (64 KB)** and opportunistically borrows **all remaining idle 4 KB pages (up to 64 frames = 256 KB on ARM)** as resident VRAM cache! When an app starts or grows its heap, `mem_mgr` calls `tlb_frames_lend()` (evicting clean frames first, dirty frames to swap if needed); when the app exits, `tlb_frames_return()` immediately expands the VRAM cache back to maximum size.
- **No moving blocks, low fragmentation:** Because RP2350 SRAM has no hardware remapping, opposing-ends placement (small/long-lived veneer & runtime allocations at one end, 4 KB TLB frames & large app blocks at the other) avoids heap fragmentation without needing compaction.

![Unified dynamic memory manager: Pico 2 SRAM-only vs. RP2350B + 8 MB PSRAM](../../docs/figures/agy_shared_lib/04_dynamic_sram_psram_map.svg){width=100%}

## 8.2 Automatic Runtime Extension to PSRAM Boards (Tier 1)

At early boot (`__attribute__((constructor(101)))`), a 20-line QMI probe checks for external 8 MB QSPI PSRAM (`0x11000000` cached / `0x15000000` uncached). The probe is only in a build with `PICO2_NO_PSRAM=OFF` (preset `agy-psram-arm`; the Pico 2 and WeAct presets leave it out). **With such a build, the same loader API and the same modules get these upgrades:**

| Resource | Base Pico 2 (SRAM Only) | Extended RP2350B (SRAM + 8 MB PSRAM) |
|---|---|---|
| **L2 / L1 / VMA Page Tables** | 48 × 2 KB = **96 KB SRAM** (32 MB VRAM) | 256 × 2 KB = **512 KB PSRAM @ `0x11000000`** → **256 MB VRAM** & **+96 KB SRAM freed!** |
| **Swap Bitmap** | 32 KB in SRAM (or partition-sized) | **32 KB in PSRAM** → **+32 KB SRAM freed!** |
| **Dynamic SRAM Arena (Tier 0)** | **256 KB** ARM (64 elastic TLB frames) / **228 KB** RISC-V (57) | **384 KB** ARM (96 elastic TLB frames) / **356 KB** RISC-V (89), on the RP2350-PiZero |
| **Swap Backend** | Tier-2 only: SPI0 microSD (~1.2–2.0 ms) | **2-Tier (`tlb_backend_tiered_init`)**: ~5.97 MB PSRAM Tier-1 (~130 µs DMA) → 1 GB SD Tier-2 |
| **Spill Heap & Linker Workspace** | SRAM only | Tier 0 SRAM first, transparently spills to **Tier 1 PSRAM** (`mem_tier::any`) |
| **Shared-Lib Writable Globals** | Fixed-VA CoW in `tlb-smmu` (`0x61B01000+`) | Fixed-VA CoW in `tlb-smmu` (`0x6F001000+`) |

### Measured Build & Verification Results (`mmu-pico2-smp-8.x`, Branch `agy-tlb-smmu-symdb-8.x`)

| Target / Verification Suite | Measured Result |
|---|---|
| **Pico 2 ARM (`agy-arm` / `agy-shell-arm`)** | **204.1 KB** Flash (`agy-shell-arm`, leaving **3.5 MB** XIP store), **256 KB** SRAM arena (64 frames) |
| **Pico 2 RISC-V (`agy-riscv` / `agy-shell-riscv`)** | **245.5 KB** Flash (`agy-shell-riscv`, leaving **3.5 MB** XIP store), **228 KB** SRAM arena (57 frames) |
| **PC test suite (`make -C agy-shlib/tests test`)** | **1,844 passed, 0 failed** (including persistent per-ISA Mini-LSM `sym_db`: 37 → 4 SD opens on `app_work`, 191 → 126 on `app_many`) |
| **QEMU ARM Cortex-M33 (`make -C agy-shlib/tests qemu-test`)** | **115 passed, 0 failed** (SRAM only), **117 passed, 0 failed** (8 MB PSRAM, more than 2 KB of the main stack never used); plus interactive `qemu-shell` / `qemu-shell-psram` |
| **WeAct board test (`-DAGY_BOARD_TEST=ON`), ARM and RISC-V (2 Jan 2027)** | ARM **84 passed, 0 failed** (stack headroom **3,644 B**), RISC-V **83 passed, 0 failed** (stack headroom **3,072 B**); the Pico 2 passed with 72 and 71 checks, before the 12 newest ones — including live `sym_db` sync & buffered bucketed compaction on real FAT32 microSD |

## 8.3 Minimal Tiered Allocator API (`core/mem_mgr.hpp`)

```cpp
enum class mem_tier : uint8_t {
    sram_only = 0, // Tier 0 SRAM only (stacks, veneers, Flash program buffer)
    any       = 1, // Tier 0 SRAM first, then Tier 1 PSRAM when there is one
    ext_pref  = 2, // Tier 1 PSRAM first (large linker buffers, caches)
};

class mem_mgr {
public:
    bool  init(void* sram_base, uint32_t sram_bytes, uint32_t tlb_floor_kb,
               void* ext_base, uint32_t ext_bytes,      // 0, 0 without PSRAM
               const mem_tlb_hooks& hooks = {}) noexcept;
    void* alloc(size_t bytes, size_t align = 8, mem_tier tier = mem_tier::any) noexcept;
    void  free(void* ptr) noexcept;
    bool  has_ext_ram() const noexcept;
    mem_stats_t stats() const noexcept;
};

mem_mgr& global_mem() noexcept;
```

If ported in the future to an MCU with **external SDRAM** (e.g., STM32H7/RP-next with FMC SDRAM), the board port simply passes `(sdram_base, sdram_size)` as Tier 1 — zero changes to `agy::reloc`, `flash_store`, or `libtlb_smmu`!

---

# 9. Minimal Project Structure & Bring-Up Roadmap

## 9.1 Repository Layout (`core/` and `loader/`: about 12,000 Lines)

```text
agy-shlib/
├── README.md, README.pdf        # The guide from cloning to running
├── docs/                         # All other Agy-ShLib documents (md and PDF)
├── CMakeLists.txt, CMakePresets.json   # One ISA per build
├── core/
│   ├── main.cpp                  # Boot, board hooks, app jobs, app launcher (~1,110 lines)
│   ├── agy_shell.{hpp,cpp}       # UART0 shell (~1,340)
│   ├── mem_mgr.{hpp,cpp}         # Dynamic SRAM + optional PSRAM tier (~360)
│   ├── flash_store.{hpp,cpp}     # Dual-directory FK_SHLIB / FK_APP XIP store (~590)
│   ├── sd_fat_cache.{hpp,cpp}    # Sector LRU cache over fat32.cpp (~250)
│   ├── load_report.{hpp,cpp}     # Option -p: addresses and caches after a load (~170)
│   ├── app_print.{hpp,cpp}       # "[pid name]" in front of the lines of apps that run together (~175)
│   ├── sym_db.{hpp,cpp}          # Per-ISA Mini-LSM SD symbol database (~2,510)
│   ├── agy_shm.{hpp,cpp}         # Named memory segments shared by apps (~380)
│   ├── cpp_runtime.{hpp,cpp}     # Exported functions, unwind hooks, threads (~1,180)
│   ├── app_heap.{hpp,cpp}        # A heap and an atexit list for each app (~280)
│   ├── atomic_rt.{hpp,cpp}       # std::atomic and the counters of shared_ptr (~290)
│   ├── wait_list.{hpp,cpp}       # Waiting threads: atomic::wait, semaphores (~110)
│   └── rt_memory, timed_wait, tlb_tables (.hpp)   # Small helpers (~90)
├── loader/
│   ├── agy_reloc.{hpp,cpp}       # Symbol index, linking, caches, attachment
│   └── veneer_emit.hpp           # SRAM veneer code (loader/ in all: ~3,510)
├── libcxx/                       # libcxx.lib: symbols.txt, mk_libcxx.py, headers
├── stdcpp/                       # StateOS stdc++ package, unchanged
├── ld/                           # Linker scripts of the firmware and the modules
├── examples/                     # libdsp, libbroker, libcompute and the seven apps
├── tools/                        # mk_symdb.py offline per-ISA SYMA/SYMR builder
└── tests/
    ├── test_agy_loader.cpp       # PC tests with real ARM and RISC-V modules
    ├── qemu/                     # Cortex-M33 tests in QEMU
    ├── board/                    # Board test (-DAGY_BOARD_TEST=ON)
    └── modules/                  # Apps and libraries of the regression tests
```

`tests/rp2350-unix-lite/fat32.cpp` of this repository and the relocation appliers of `SCL-shared-new` are used as they are; `tlb_smmu/` with the three changes of chapter 6.

## 9.2 Five-Phase Implementation & Verification Plan

This was the plan; all five phases are done. What is tested today, and where: `cpp-agy.md`, section 12.

| Phase | Milestone | Verification Gate |
|---|---|---|
| **1. Host Linux Prototype** | Build `dsp_iface.hpp`, `libdsp.so`, `app_alpha` (`-rdynamic`), and `app_beta` (`-rdynamic`) natively on Linux. | Both apps pass reciprocal virtual dispatch (`IFilter::process`, `Pipeline::app_bias`, `DspMonitor::on_batch`, `IHostService::log_tag`) with `0` failures. |
| **2. `mem_mgr` + `tlb_smmu` Bring-Up** | Boot minimal kernel on Pico 2 (about 120 KB SRAM static on ARM, L2 tables and bitmap not counted), initialize `mem_mgr` + elastic TLB frames + SD swap + optional QMI PSRAM probe. | `tlb_vmalloc(2 MB)` read/write checksum passes; `tlb_frames_check() == 0`; PSRAM board auto-switches to 256 MB VRAM + Tier-1 swap. |
| **3. `agy::reloc` Symbol Index & Single-Copy `FK_SHLIB`** | Implement `sym_index` (`STB_GLOBAL > STB_WEAK`), chunked 4 KB Flash streaming, and Flash hashed export tables. | Link `libdsp-arm.lib` **once** (`FK_SHLIB` count = 1); verify $O(1)$ lookup count and CRC32 warm-cache hit across power cycle. |
| **4. Adaptive SRAM Veneers (`Lib ↔ App`)** | Implement 16 B SRAM veneer allocator with Mode A (direct ~12 ns) and Mode B (per-ASID `0x61B00000+k*4`). | Run `app_alpha-arm.elf` then `app_beta-arm.elf` (sequentially in Mode A, then concurrently in Mode B) against the **exact same Flash copy** of `libdsp-arm.lib`; verify isolated `g_batches_done` and 0 Flash rewrites! |
| **5. Caches & Benchmarks** | Enable FAT32 sector LRU cache (C4) and benchmark cold link vs. warm cached launch vs. PSRAM-extended run. | Measure cold link time, warm launch time (< 50 ms), single-app veneer latency (~12 ns), and 2 MB VRAM DSP throughput on both base Pico 2 and PSRAM RP2350B. |
