---
title: "C and C++ apps as ELF objects: the loader and the C++ runtime (design)"
subtitle: "SCL scl::reloc, app_elf linking, EHABI/DWARF exceptions and native/guest runtime rules"
date: "22 December 2026"
---

# 1. What this is

Every app of RP2350-UnixMixt is an **`.ELF` file**: the compiler's
relocatable object (`gcc -r`), placed and linked by the OS when it runs
(`exec`), with SCL's `scl::reloc`. An app is written as a normal C or C++
program (`main (argc, argv)`, `printf`, global objects, `new`, exceptions)
with the small C library **libunix**. This note describes how that works:
the file, the loader, the slot, the C++ runtime, the guest case and the
memory it costs. How to write and build an app step by step is in
`new_app.md`; the four ARM / RISC-V cases side by side, and the limits, in
`elf_combinations.md`.

**State (18 December 2026):**

| | ARM root | RISC-V root |
|---|---|---|
| ARM C apps | native | guests on Core 1 (`arm_sup`) |
| RISC-V C apps | guests on Core 1 (`rv_sup`) | native |
| ARM C++ apps (globals, `new`, exceptions, RTTI) | native, runtime in the OS | guests, runtime in `arm_sup` |
| RISC-V C++ apps (globals, `new`, exceptions, RTTI) | guests, runtime in `rv_sup` (Section 7.3) | native, runtime in the OS (Section 7.3) |
| Board | Both no-PSRAM profiles (`pico2` 4 MB, `weact-rp2350` 16 MB) use the lean boot (`PICO2_NO_PSRAM=1`): runs a short self-test instead of the full one (`bigcpp`, `exec -l`; with `--all` and the test apps 219 pass / 0 fail ARM, 219 / 0 RISC-V on the Pico 2), seeds 64 files (76 with `--all`), enters shell. WeAct hardware validation (18 December): `mux.py --test` 19/19 and `test-shell.py` 48/48 on ARM and RISC-V | same lean boot; RISC-V `.data.amo` AMO init fixed for no-PSRAM startup; WeAct RISC-V validated 48/48 |

Numbers marked *measured* come from the code or from builds with the
project's compilers (`xpacks/.bin`).

# 2. Goal and constraints

**Goal:** apps written in ordinary C and C++, with
- global variables, and global objects with constructors and destructors;
- `new` and `delete`;
- virtual functions;
- exceptions and RTTI;
- `main (argc, argv)` and `printf`.

**Constraints:**

1. **No packer and no host tool.** The app file is what the compiler and
   linker produce. All the work is done at `exec`, by code in the OS.
2. **The app's code runs from its streamed flash extent** (both no-PSRAM profiles; cache globals in 24 KB SRAM) **and its heap/stack live in the shared SRAM arena**. There is no RAM loader.
3. **The C++ runtime is in the system, once:** `operator new` / `delete`,
   the `__cxa_*` functions and the unwinder. Apps import them by name; they
   do not carry them.
4. **One file runs on both roots:** natively on the root of its ISA, as a
   guest on Core 1 of the other.

# 3. The picture

![An .ELF app from the compiler to its first instruction](figures/elf-load.svg){width=100%}

The ELF object *is* the format: it already holds the section sizes, the
symbol names and the relocations. The file itself is not copied to RAM:
`exec` reads it from the SD card as a stream and links it into flash; the
card keeps it.

# 4. The loader: SCL's `scl::reloc`

SCL (`https://github.com/dan-maio/SCL-shared-new`) is a source-only C++
library of ELF loaders for Cortex-M, built as INTERFACE CMake targets like
µOS++. `scripts/clone-deps.sh` clones it, with its `common-elf-reader`
submodule (`--recurse-submodules`), into `build/xpacks/@dan-maio/`, and
applies the patches of `patches/` that are not yet on the local branch
(`tlb-smmu-local`, matched by subject); since 30 December 2026 SCL's are on its `master` and no longer applied (history: `patches.md`).

What `scl::reloc` does, and why it fits:

| `scl::reloc` | Here |
|---|---|
| loads an `ET_REL` object into a RAM arena or stream sink the caller gives | streamed flash cache: code goes to the app-store extent and globals to the 24 KB SRAM cache region |
| copies only the `SHF_ALLOC` sections; `.bss` is zeroed, not stored | data goes into the cache-globals block |
| resolves undefined symbols through a resolver the caller gives | the OS's (or `arm_sup`'s) export table |
| applies the relocations; no GOT, no PLT | the app's code is plain code after loading |
| sorts the `.ARM.exidx` sections into one table and registers it (`dl_exidx_register`) | exceptions |
| keeps no global state of its own; calls `scl_loader_lock` / `unlock` (recursive) | several processes (`max_procs` 3 on `pico2`, 5 on WeAct), 2 cores |

The patches:

| Patch | What |
|---|---|
| `SCL-shared-new/0001` | `reloc::load_no_init()` (load without running the constructors) and `reloc::section_ranges()` (where `.init_array` / `.fini_array` are) |
| `SCL-shared-new/0002` | `module::used` is the real end of what the loader put in the arena: alignment padding and the sorted `.ARM.exidx` table included (the heap began on top of that table before) |
| `SCL-shared-new/0003` | RISC-V (RV32) relocatable objects: `EM_RISCV`, `SHT_RELA`, the RISC-V applier (`include/reloc/riscv-reloc.hpp`; Section 10) |
| `SCL-shared-new/0004` | `reloc::load_split_no_init()`: the code (sections that are not writable, the sorted `.ARM.exidx`) to one area and the globals to another, each with a buffer and a run address (the address the code is linked for may differ from where it is written: for flash later). `module::code_run`, `data_run`, `data_used`, `exidx_base`, `exidx_count` |
| `SCL-shared-new/0005` | `reloc::load_split_set_no_init()`: a group of modules (an app's libraries) loaded together into one code area and one data area, resolving each other's symbols, cycles included (`libraries.md`) |
| `SCL-shared-new/0006` | `ext_first` resolution order for `load_split_set_no_init()` (caller's OS/units before the group) |
| `SCL-shared-new/0007` | `reloc::measure_split_set_no_init()` and `load_split_set_stream_no_init()`: `byte_source` inputs, exact layout without copying, chunked relocation to a run-address sink (the flash extent), streamed exports and sorted `.ARM.exidx`; `MAX_SECTIONS` 64 |
| `elf32_read_parse-new/0001` | `R_ARM_THM_JUMP24` to a Thumb function is a plain branch (GCC emits it for tail calls); the check was inverted |

**Constructors are not run by the loader** (`load_no_init`): the loading
thread is the shell, so `operator new` in a constructor would not know its
process, and a guest's constructors are code of the other ISA. They run in
the app's own thread, or on Core 1 (Section 6).

**Why `scl::reloc`, and not SCL's other loaders** (each tried with the
project's compilers):
- `-fPIC -shared`: ARM C++ with exceptions does not link (`R_ARM_REL32
  against _ZTIi ... can not be used when making a shared object`); the
  RISC-V GCC here has no `-shared` or `-pie`;
- a linked executable must resolve every import at link time;
- `scl::static` needs `std::vector` / `std::string` and patches main's GOT.

SCL loads libraries, not programs: the program part (`main`, `argc` /
`argv`, the C library) is on the app side, in libunix.

### 4.1 The streamed split-set API and its limits

Patch 0007 adds `measure_split_set_no_init()` and
`load_split_set_stream_no_init()`. Sources are `loader::byte_source`s;
`measure` computes exact code/data/exidx bytes without copying;
`load` fills/relocates one scratch-sized chunk at a time and hands code to
`stream_sink` in strictly ascending, contiguous run addresses, appending
the sorted `.ARM.exidx` at the end. `module::source` preserves access to
ELF symbols/sections without keeping the whole image in RAM.

Limits: SCL remains freestanding (no heap), `MAX_SECTIONS = 64`,
`MAX_SET = 16` modules (app + at most 15 libraries). The sink cannot
scatter, reorder or overwrite emitted code. `stream_options.scratch` must
be ≥32 B, `exidx` scratch ≥8 B per entry (4-byte aligned), and writable
sections still need a RAM `area`. Sorting exidx is in RAM. The caller must
keep sources alive for later symbol/section queries, register/unregister
unwind tables, run constructors (`section_ranges`), and commit or roll
back the flash transaction; the loader also does not write store metadata.
Inputs must implement random-access `read_at`; SCL has no I/O cache (the OS
supplies the FAT sector-cached source or flash memory source). Existing non-PIC `ET_REL` and relocation restrictions remain; the OS no
longer loads apps into RAM. Streaming removes
whole-code RAM staging, not globals/heap/stacks/workspace, and no dedicated
board timing benchmark for streamed loads is recorded yet.

# 5. The app file

An app is a relocatable ELF object, made by the normal compiler with `-r`
(partial link). `tests/rp2350-unix-mixt/elf-app.mk` holds the tools and the
flags of both ISAs; `cmake/guest-apps.cmake` (`app_elf()`) builds the
built-in apps the same way.

| | ARM | RISC-V |
|---|---|---|
| CPU flags | `-mcpu=cortex-m33 -mthumb -mfloat-abi=hard -mfpu=fpv5-sp-d16 -mlong-calls` | `-march=rv32imc_zicsr_zifencei_zba_zbb_zbs -mabi=ilp32 -mcmodel=medany -mno-relax -msmall-data-limit=0` |
| common | `-Os -ffreestanding -fno-pic -nostdlib`, `-r -Wl,--force-group-allocation -T apps/app_elf.ld` | same, plus `-fno-asynchronous-unwind-tables -fno-unwind-tables` |
| libraries | libunix-arm (`crt0-arm.o`, `libunix-arm.a`, `libgcc-app-arm.a`) | libunix-rv (`crt0-rv.o`, `libunix-rv.a`), the toolchain's `-lgcc` (soft float) |
| after the link | `objcopy --strip-unneeded -R .comment -R .ARM.attributes` | `objcopy --strip-unneeded -R .comment -R .riscv.attributes` |
| file | `myapp-arm.elf` | `myapp-riscv.elf` |

- **`-mlong-calls`** (ARM): a call to an imported function goes through a
  literal word (`R_ARM_ABS32`), so it reaches any address.
- **`-mno-relax`** (RISC-V): the loader does not shrink code like a linker.
- **The 64-section limit.** SCL keeps at most 64 sections per module
  (`MAX_SECTIONS`). C++ makes a section, a relocation section and a group
  for each inline function and vtable (CPPDEMO as plain `-r`: 60).
  `--force-group-allocation` dissolves the groups and `apps/app_elf.ld`
  merges the sections into a few (14 for CPPDEMO, whatever the app's size).
  The script also puts RISC-V's small-data sections into `.data` / `.bss` /
  `.rodata` (apps do not own `gp`) and drops `.eh_frame`.
- **Stripping** removes the symbols no relocation names. The loader needs
  the rest: the imports, `app_entry`, and the symbols the relocations use.

## 5.1 libunix (`tests/rp2350-unix-lite/libunix/`)

- `crt0.c` defines `app_entry (const unix_api_t* sys, uint32_t arg)`, the
  symbol the loader looks for. It keeps `sys` in `__unix_sys` and calls
  `main (argc, argv)` with the block `arg` points to. The return value of
  `main` is the exit code.
- `stdio.c` (`printf` and family), `string.c`, `sys.c`: the OS calls, under
  POSIX names where there is one (`getpid`, `usleep`, `sleep`,
  `sched_yield`, `sched_getcpu`, `mmap`, `munmap`, `mprotect`), the others
  as `sys_*`.
- It calls the OS only through the `sys` table, so it **imports nothing**:
  a C app is an `.ELF` with no undefined symbols, and runs anywhere.
- `%f` is computed in `float`: `double` would pull about 4 KB of libgcc
  into every app that prints a float. A half rounds up (`%.0f` of 2.5 gives
  3; glibc gives 2).
- `libgcc-app-arm.a` is libgcc without its ARM unwinder (`unwind-arm.o`,
  `libunwind.o`, `pr-support.o`, `unwind-c.o`): the system has one and
  exports it, so the app does not carry a second copy (CPPEH would be 17 KB
  instead of 7.6 KB).
- Built by `make` in its folder (`build-arm/`, `build-rv/`, for the
  standalone Makefiles) and by CMake (`build/<root>/apps/libunix-arm/`, `libunix-rv/`).

## 5.2 `argc` / `argv`

`exec NAME a b c` puts `NAME a b c` into the slot (`proc_slot_t::args`, a
`unix_args_t` of `unix_abi.h`: `argc`, `argv[9]`, 128 bytes of strings) and
passes its address as `arg`. At most 8 words and 128 bytes: the rest is
cut, with a warning. `spawn` passes only the name.

## 5.3 Sizes (measured)

| App | File | Placed |
|---|---|---|
| `oper-arm.elf` / `oper-riscv.elf` | 4,808 / 20,976 B | 3,068 / 7,940 B |
| `tpc-arm.elf` / `tpc-riscv.elf` | 6,972 / 24,136 B | 3,348 / 8,924 B |
| `mat-arm.elf` / `mat-riscv.elf` | 9,240 / 29,904 B | 5,504 / 10,920 B |
| `cppdemo-arm.elf` | 6,268 B | 3,000 B |
| `cppeh-arm.elf` | 7,608 B | 3,592 B |
| `quiet-riscv.elf` (no `printf`) | 3,836 B | 864 B |

A RISC-V file is 2.6 to 4.5 times its placed size: the toolchain's libgcc was
built with relaxation, so every branch in its soft-float routines carries a
relocation and a local symbol, which stripping must keep. Every RISC-V app
that prints carries libgcc's soft float (about 7 KB placed) for `printf`'s
`%f`.

# 6. Loading, step by step (`proc_spawn`, `cache_build`)

1. **Read / cache:** on both no-PSRAM profiles the normal path opens the
   app (and needed `.lib` files) as FAT32 / cached `FK_LIBFILE` byte
   sources, measures exact sizes and streams code into a flash app-store
   extent (`cache_build`, SCL patch 0007); a hit reuses the extent. The
   initial globals template is kept in the extent; each app's globals block
   is in the 24 KB SRAM cache-globals region; without the store `exec`
   refuses the app. The seed (`seed-apps.py --max`) allows the app store's
   size (1 MB `pico2`, 12 MB WeAct); `rx` / `tx` borrow the pool's largest
   free block; `xfer.py` stops above the smaller root pool (128 KB on both
   boards). Anything not starting with `\x7fELF` is
   refused (`is not an .ELF app`).
2. **Native or guest:** `e_machine` 40 (ARM) or 243 (RISC-V). Of the root's
   ISA the app runs natively, else as a guest on Core 1. Any other value is
   refused.
3. **Make room / measure:** the app's needs come from its `.unix_needs`
   section (`elf_needs`, `UNIX_APP_NEEDS`; profile defaults otherwise). On
   the flash-cache path `measure_split_set_no_init()` gives exact
   code/data/exidx sizes; a flash extent is allocated, a globals block is
   taken from the 24 KB SRAM cache region, and two SRAM pool blocks hold
   the heap and the main stack. `.unix_share` libraries become global fixed-VA
   `FK_LIBSHARE` units; all other libraries link with the app.
4. **Load:** on the flash-cache path
   `reloc::load_split_set_stream_no_init()` streams code/exports into the
   extent, relocates data into the globals block, and the initial globals
   template is written into the extent. `.bss` is zeroed, imports are resolved and relocations are
   applied (ARM `SHT_REL` or RISC-V `SHT_RELA`: either root loads either
   kind, it is data work). The resolver (Section 7):
   - native ARM app on the ARM root: the OS's export table;
   - ARM guest on the RISC-V root: `arm_sup`'s export table;
   - native RISC-V app on the RISC-V root: the OS's export table (the same
     runtime, with the frame-table functions; Section 7.3);
   - RISC-V guest on the ARM root: `rv_sup`'s export table;
   - every app: also the exports of its libraries (`libraries.md`).
5. **Record**, while the file is still there (`reloc::sym` reads its
   symbol table): `app_entry`, the `.init_array` / `.fini_array` ranges,
   the heap (a pool block of the declared or default heap size) and
   `p->code_base` (where the code runs: its flash copy; the heap and the
   main stack are two pool blocks, freed and the unwind table unregistered
   when the process is reaped).
   libunix's `__unix_sys` is set now (the OS's table, or the supervisor's
   for a guest), so a constructor may already call `printf`.
6. **Run:**
   - native: the process thread (`proc_trampoline`) runs the constructors,
     `app_entry`, then the destructors (the `atexit` list, then
     `.fini_array`, both in reverse);
   - ARM guest: Core 0 fills the task slot of the mailbox (code, entry,
     argument block, stack, heap, `.init_array` / `.fini_array`, the unwind
     table) and Core 1's `arm_sup` does the same in `arm_task_run`;
   - RISC-V guest on the ARM root: Core 0 fills the task slot the same way
     and `rv_sup` runs the constructors, `app_entry`, then the `atexit`
     list and the destructors (`rv_task_run`).
   - With libraries, their constructors run first and their destructors
     last (the slot's `lib_hdr_t`).
7. **End:** every block of the process goes back to the pool whole, so a
   leak in an app cannot leak the system. The unwind table is unregistered
   when the process is reaped.

# 7. The C++ runtime and what is exported

## 7.1 The parts

| Part | How |
|---|---|
| `malloc`, `free`, `calloc`, `realloc`, `new`, `delete` (all forms) | a first-fit heap per slot: blocks of `[8-byte header | payload]`, free neighbours merge while searching |
| `operator new` out of memory | the app thread ends with `-1` (`fatal: out of memory in operator new`); the `nothrow` forms return null |
| global constructors / destructors | `.init_array` before `app_entry`; `__aeabi_atexit`, `__cxa_atexit`, `atexit` (native: a list on the process heap, no fixed limit; guests: 16 entries) and `.fini_array` after, in reverse |
| function-local statics | `__cxa_guard_acquire` / `release` / `abort` |
| `__cxa_pure_virtual`, `__cxa_deleted_virtual` | the app thread ends with `-1` |
| exceptions, RTTI | the **full** libsupc++ (the newlib nano one has no unwind tables: a throw could not leave `__cxa_throw`) and libgcc's ARM EHABI unwinder |
| memory helpers | `memcpy`, `memmove`, `memset`, `memcmp`, `strlen`, `strcmp`, the `__aeabi_mem*` forms (GCC emits some by itself) |

Three parts of libsupc++ are replaced, so that apps do not share state and
do not use a system heap:

- `__cxa_get_globals(_fast)`: one 12-byte exception state per app thread
  (libsupc++ has one for the whole system, as newlib has no threads);
- `__cxa_allocate_exception` / `__cxa_free_exception`: exception objects on
  the slot heap. The header before each one is the ABI's
  `__cxa_refcounted_exception` for ARM EHABI, 128 B, checked by a
  `static_assert` from `<unwind.h>`;
- the terminate handler: an uncaught exception ends only the app thread
  (`fatal: uncaught C++ exception (std::terminate)`), not the system.

## 7.2 The ARM runtime: the ARM root's OS, and `arm_sup`

The ARM runtime is ARM code, so it can serve only ARM apps, and it must run on
the core that runs the app.

| | ARM root (native ARM apps) | RISC-V root (ARM guests on Core 1) |
|---|---|---|
| where | `main.cpp`, `ELF_NATIVE_RT` | `tests/rp2350-unix-mixt/arm_sup/arm_rt.c` |
| export table | `g_app_exports[]` + `APP_RT_SYMBOLS` | `shared/arm_sup_exports.h` (100 names), table built by `arm_exports.c` |
| heap lock, guards | µOS++ mutexes (2 cores, 2 threads per app) | none: Core 1 switches tasks only when a task yields |
| exception state | per app thread (`proc_slot_t::eh_globals`) | per task |
| unwind tables | SCL's registry and `__gnu_Unwind_Find_exidx` (SCL) | the app's table from the task slot, else `arm_sup`'s own (`__exidx_start` / `__exidx_end`) |
| uncaught exception, `abort` | `fatal: ...`, the thread ends | `[ARM guest] fatal: ...`, the task ends |

Each runtime name is declared by its linker name (an `asm` label), so the
linker pulls it from libsupc++ or libgcc; only its address goes into the
table. The OS API itself stays the `sys` table passed to `app_entry`.

**Why the runtime for ARM guests is on Core 1, not on Core 0:** sending
each call to the RISC-V OS would make every `new` a round trip between the
cores; and the unwinder cannot run on Core 0 at all, since it walks the ARM
app's registers and stack and Core 0 is a RISC-V core.

## 7.3 The RISC-V runtime: the RISC-V root's OS, and `rv_sup`

The same parts, for RISC-V apps, built from the RISC-V toolchain's full
libsupc++ and libgcc's DWARF unwinder (`unwind-dw2.o`, `unwind-dw2-fde.o`).

| | RISC-V root (native RISC-V apps) | ARM root (RISC-V guests on Core 1) |
|---|---|---|
| where | `main.cpp`, `ELF_NATIVE_RT` (the kernel links libsupc++ of the `rv32imc/ilp32` multilib) | `tests/rp2350-unix-lite/rv_sup/rv_rt.c`: 8 KB of SRAM at `0x2007C000`; libsupc++ and the unwinder in flash at `0x102F0000` (`rv_sup_xip.bin`, 38,320 B, in the ARM root's image) |
| export table | `g_app_exports[]` + `APP_RT_SYMBOLS` (the ARM-only names left out) | `shared/rv_sup_exports.h` (85 names), table built by `rv_exports.c` |
| heap | per slot, grows from the SRAM pool | per slot; grows by up to 4 regions from Core 0 (`RV_RPC_HEAP_GROW`) |
| heap lock, guards | µOS++ mutexes | none: cooperative |
| exception state | per app thread | per task |
| exception object header | 96 B (`__cxa_refcounted_exception` on RISC-V) | 96 B |
| unwind tables | DWARF `.eh_frame`: each module registers its own (crtbegin's constructor calls `__register_frame_info`); the OS keeps each process's list in its heap (no fixed cap; was 18) and drops what is left at its end; the kernel's own registered at boot (`__eh_frame_start`, `unix_rv.ld`); lookups serialised across the two cores (`--wrap=_Unwind_Find_FDE`) | the same, per task (`--wrap=__register_frame_info`); `rv_sup`'s own tables registered at its start; libgcc's sort `malloc` fails (`rt_fde_malloc`), so lookups are linear |
| uncaught exception, `abort` | `fatal: ...`, the thread ends | `[RISC-V guest] fatal: ...`, the task ends |

A RISC-V module built with exceptions links the toolchain's `crtbegin.o`
first and `crtend.o` last (`libunix/build-rv/crtbegin-rv.o`, `crtend-rv.o`)
and `-T apps/app_elf_eh.ld`, which keeps `.eh_frame`; it links
`libgcc-app-rv.a` (libgcc without the unwinder), so it carries no second
unwinder (`libraries.md`, "RISC-V C++ and exceptions").

# 8. A process: code, data, heap and stacks

![Where an app lives: streamed flash extent, SRAM cache globals, and SRAM pool heap/stack](figures/slot-layout.svg){width=100%}

- `s_procs` is bookkeeping only: at most `max_procs = 3` descriptors on `pico2` (5 on `weact-rp2350`),
  about 0.9 KB each, taken from the SRAM pool on admission. On the streamed flash-cache path a
  process's code and ordinary libraries live in its flash app-store extent,
  its globals in a block of the 24 KB SRAM cache-globals region, and
  its heap and main stack in two blocks of the SRAM pool; a third block holds
  the second thread's stack while that thread exists.
- The heap is 4 KB by default on `pico2` (6 KB on `weact-rp2350`), or what
  the app declares with `UNIX_APP_NEEDS`. `operator new` finds the process
  from the calling thread (`current_proc()`, native) or the running task
  (`g_cur_slot`, `arm_sup` and `rv_sup`).
- Big data belongs in virtual memory (`mmap`, `sys_vmalloc`), not in the
  process heap.
- The sizes are in the selected `os_config*.json`: `default_stack_kb`
  (8 `pico2`, 12 WeAct), `thread_stack_kb` (2 / 3), `default_heap_kb`
  (4 / 6), `sram_pool_kb_arm` (160), `sram_pool_kb_riscv` (128 / 120),
  `max_procs` (3 / 5), `guest_max_tasks` (3 / 5), `frames_kb` (64),
  `frames_min_kb` (64), `l2_tables` (48), `vram_window_mb` (32),
  `flash_cache_globals_kb` (24) (README §6.6).

## 8.1 Big code

There is one code mode: the app and its libraries are stream-linked into a
Flash `FK_APP` extent at `exec` and run XIP, with full `.lib`/newlib/C++
runtime support. Code size is limited by the app store (1 MB `pico2`,
12 MB WeAct), not by RAM. Apps that are not running stay on the SD card; a
copy in flash is dropped only when room is needed. Big data goes to VMEM.
See `big_code_and_data.md` and the `bigcpp` test.

# 9. Guest apps (the other ISA, on Core 1)

- **The loader runs on the root, in `proc_spawn`**, for both kinds of
  objects: relocation is data work, so a RISC-V OS relocates an ARM object
  and the other way round.
- **Imports of an ARM guest resolve against `arm_sup`.** The names are in
  `tests/rp2350-unix-mixt/shared/arm_sup_exports.h` (an X-macro), used
  twice:
  - `arm_sup/arm_exports.c` builds the table: the number of entries, then
    the addresses in that order. Word 7 of `arm_sup`'s vector table points
    at it; word 8 is `&g_arm_api`, the `sys` table of the guests;
  - Core 0 (`main.cpp`, `guest_sup_resolve`) has the names and reads the
    addresses from the `arm_sup` image in its own flash
    (`g_seed_arm_sup_bin`), so linking needs no running Core 1.
- Core 0 writes word 8 into the app's `__unix_sys`.
- **The task slot** (`rv_task_slot_t`, in both `rv_sup/rv_bridge.h` and
  `shared/guest_bridge.h`, which describe the same mailbox; 116 bytes,
  checked by a `static_assert`): code address, entry offset, argument,
  stack top, the command / state / exit / stop words, for C++ guests
  the heap bounds, `.init_array` / `.fini_array` and the unwind table, and
  for the libraries `lib_hdr` (their window header), `lib_code` and their
  unwind table.
  SCL's loader builds the sorted `.ARM.exidx` table and registers it on
  Core 0; Core 0 reads it back with `__gnu_Unwind_Find_exidx (image base)`
  and puts it in the task slot. `rv_sup` uses only the constructor and
  library fields.
- **`arm_task_run`** (Core 1, on the task's stack): clears the task's
  exception state and atexit list, sets up the heap, runs `.init_array`,
  calls `app_entry`, runs the atexit list and `.fini_array`, and ends the
  task with the exit code.
- **RISC-V guests** (`rv_sup`, on the ARM root): the same, with
  `rv_sup`'s table (`rv_sup_exports.h`): heap (the slot's first region, then
  up to 4 regions from Core 0, `RV_RPC_HEAP_GROW`), `new`/`delete`, `atexit`, exceptions (DWARF frame tables,
  registered by each module), RTTI, `errno`.
- A guest gets no threads (`thread_create` returns `-1`) and shares Core 1
  cooperatively with the other guests.

# 10. RISC-V: the relocation applier

`include/reloc/riscv-reloc.hpp` (header only) and `apply_relocs_riscv()` in
`reloc-loader.cpp` (patch 0003):

- `place_module` takes `EM_RISCV` as well as `EM_ARM` and records it in
  `module::machine`; `apply_relocs` takes `SHT_RELA` (12-byte entries,
  explicit addend) for RISC-V and `SHT_REL` for ARM.
- Types: `32`, `32_PCREL`, `BRANCH`, `JAL`, `RVC_BRANCH`, `RVC_JUMP`,
  `CALL`, `CALL_PLT`, `PCREL_HI20`, `PCREL_LO12_I` / `_S`, `HI20`,
  `LO12_I` / `_S`, `ADD8/16/32`, `SUB6/8/16/32`, `SET6/8/16/32`. Branch
  ranges are checked. `RELAX` and `ALIGN` are ignored: nothing is relaxed,
  so the code stays as the assembler made it.
- A `PCREL_LO12` names the `auipc` (its symbol is the label of the
  `auipc`); its value is that of the `PCREL_HI20` at that site, looked up
  in the same section.
- No `GOT_HI20` and no TLS: apps are not PIC and have no thread-locals. An
  unknown type is logged (`[scl] riscv: unsupported relocation type NN`)
  and refused.
- ARM, for comparison: `ABS32`, `TARGET1`, `THM_CALL`, `THM_JUMP24`,
  `MOVW` / `MOVT`, and with exceptions `PREL31`, `TARGET2`.

# 11. Concurrency

- **One loader context at a time:** `proc_spawn` reads under `s_fs_mtx`;
  the SCL lock (`scl_loader_lock` / `unlock`, a recursive µOS++ mutex)
  covers placing and relocating. Loads into different slots share no
  memory.
- **No unload while code runs:** a slot is reused only after all its
  threads (or its guest task) ended; the unwind registration is removed
  then. Cached extents are pinned while in use.
- **The unwinder's table list** (SCL's registry: `DL_EXIDX_MAX` entries,
  `4 × max_proc_slots` and at least 16 — 64 with `max_proc_slots = 16` —
  covering an app's code block and its libraries) is shared by both cores and changed
  under the loader lock.
- **No lazy binding:** everything is bound at load.

# 12. Memory (Pico 2 no-PSRAM build)

| | ARM root | RISC-V root |
|---|---|---|
| RAM in linker script | 496 KB (`0x20000000`–`0x2007C000`); next 16 KB hold `rv_sup` 8 KB, mailbox and stack; last 8 KB of 520 KB unused | 488 KB (`0x20000000`–`0x2007A000`); next 24 KB hold `arm_sup` 20 KB, mailbox and stack; last 8 KB unused |
| guest supervisor | `rv_sup.bin` in SRAM and `rv_sup_xip.bin` in flash at `0x102F0000` (libsupc++, DWARF unwinder, frame tables) | `arm_sup.bin` in SRAM: supervisor and C++ runtime of ARM guests |
| C++ runtime in kernel | full libsupc++ and ARM EHABI unwinder (flash) | full libsupc++ and libgcc DWARF unwinder (flash), frame tables registered at boot |
| SRAM arena / pools / defaults | floor 64 KB; arena 224 KB = 56 × 4 KB frames when the pool is empty; pool 160 KB; defaults 8 KB stack, 4 KB heap, 2 KB thread stack; `max_procs = 3`; spare 16,376 B to `0x2007C000` | floor 64 KB; arena 192 KB = 48 × 4 KB frames; pool 128 KB; same defaults; `max_procs = 3`; µOS++ heap = 49,584 B (~48 KB, link floor 48 KB) |

No PSRAM is present on the `pico2` (4 MB) or `weact-rp2350` (16 MB)
profiles. `weact-rp2350` uses `max_procs = 5`, 12/6/3 KB defaults and a
128 KB RISC-V pool (192 KB arena, 48 frames), with 16,216 B ARM spare and
49,456 B RISC-V heap. The lean image runs a short self-test instead of
the full one (`bigcpp`, `exec -l`) and seeds the 64-file set (76 with
`--all`) plus README.TXT. A new static SRAM buffer must leave enough
µOS++ heap for boot and scheduler stacks (the RISC-V link refuses less than
48 KB).

# 13. Tests

**QEMU** (`mps2-an505`, Cortex-M33; riscv32 `virt` for RISC-V apps):

| What | Result |
|---|---|
| CPPDEMO native, the loader block of `main.cpp` | 11 checks pass, both destructors run, heap fully free |
| CPPEH native | 9 checks pass: throw / catch of an `int` and a class, a throw through 6 frames with destructors, `throw;`, `catch (...)`, an exception in a constructor under `new`, `std::exception`, `dynamic_cast`, `typeid`; the exception state clear and the heap free after |
| an uncaught `throw`, native | `fatal: uncaught C++ exception (std::terminate)`, only that thread ends |
| CPPDEMO and CPPEH as ARM guests: linked against `arm_sup`'s table, run by `arm_task_run` (`arm_rt.c` as is) | 0 failed checks, heap fully free |
| an uncaught `throw` in an ARM guest | `[ARM guest] fatal: uncaught C++ exception (std::terminate)`, the task ends with `-1` |
| RISC-V apps natively (OPER-RV, TPC-RV, MAT-RV, the `apps_rv` built-ins) | the right output and exit codes |
| error paths | an unknown import: `[scl] unresolved import: NAME`; a linked executable: `not a relocatable object (build it with -r)` |

**Board** (`pico2` and `weact-rp2350`, lean no-PSRAM port):

| | ARM root | RISC-V root |
|---|---|---|
| boot | lean boot: short self-test (`bigcpp`, `exec -l`; with `--all` and the test apps 219 pass / 0 fail), then the shell; streamed flash cache active | same (219 pass / 0 fail with `--all` and the test apps); `.data.amo` AMO init fixed for no-PSRAM startup |
| `mux.py --test` | WeAct 19/19 (dynamic PTYs, SHM, keyboard/kill, `free` arena frames) | WeAct 19/19 |
| `test-shell.py` | WeAct 48/48 (shell/FAT32, `vtest`, `shm_cpp`, `shx`, 14 shared-library app tests; `--mat` optional) | WeAct 48/48 |

The full self-test's C++ group (2 checks per app; not run by the lean boot
of these boards): `exec cppdemo-arm.elf` / `cppeh-arm.elf`, then `wait`; the
app returns the number of its failed checks, so exit 0 is a pass.

**PSRAM board (PiZero), 28 December 2026** (`--all`, 66 apps and 44 libraries): ARM root
471 pass / 0 fail; RISC-V root 469 pass / 0 fail / 4 skipped. Both include
a C++ app that ends the hard way (an uncaught exception; out of memory in `new`, after `new (std::nothrow)` returned null), for each ISA: then another app in its slot and the app normally again (6 checks per ISA, plus 1 on the RISC-V root: no ended process keeps unwind tables). The RISC-V C++ library apps (`cyc-fmif-c1-c2-cpp3`,
`eh-cppeh-ehx`: a throw in `cppeh` caught in `ehx`, `sh-cppsh`, `sa`, `sb`,
`nl`) pass natively on the RISC-V root and as guests with `rv_sup` on the
ARM root.

# 14. What C++ allows

| Feature | ARM apps (both roots) | RISC-V apps (both roots) |
|---|---|---|
| templates, classes, virtual functions | yes | yes |
| global variables (`.data`, `.bss`) | yes | yes |
| global objects with constructors / destructors | yes | yes |
| `new` / `delete`, `malloc` / `free` | yes, on the slot heap | yes, on the slot heap |
| function-local statics (guarded) | yes | yes |
| exceptions, RTTI | yes (`-fexceptions -frtti`) | yes (`-fexceptions -frtti`, with crtbegin/crtend and `app_elf_eh.ld`) |
| `thread_local` | no | no |
| standard library | header-only parts, what the export list has, newlib (`libc-arm.lib`) | header-only parts, what the export list has, newlib (`libc-riscv.lib`) |

No `iostream`, `std::string` or containers that allocate through the
library: they need parts of libstdc++ that are not exported.

# 15. Decisions

| Question | Decision |
|---|---|
| file format | the compiler's relocatable object, `.elf`, long names (`name-arm.elf`, `name-riscv.elf`) |
| loader | SCL's `scl::reloc`, cloned and patched by `scripts/clone-deps.sh` |
| program support | on the app side, libunix (`crt0`: `main (argc, argv)`) |
| process memory | streamed flash cache: code in the app-store extent, globals in 24 KB SRAM, heap + stack in the shared SRAM arena (pools 160/128 KB Pico 2 ARM/RV; 160/128 KB WeAct); sizes from `UNIX_APP_NEEDS` or defaults (8/4/2 KB Pico 2; 12/6/3 KB WeAct) |
| app code | normal cached path: streamed to the flash app store (`pico2` 1 MB at `0x10300000`, `weact-rp2350` 12 MB at `0x10400000`), SCL patch 0007; globals in the 24 KB SRAM cache region. The only code mode: no RAM loader, no paging, no overlays |
| file limit | cache path measures exact streamed layout (seeded `.elf` ≤ app-store size: 1 MB `pico2` / 12 MB `weact-rp2350`; `.lib` ≤1 MB) and requires heap + stack in the pool; pushed files ≤ the smaller root pool (128 KB on both boards; `xfer.py`) |
| libgcc soft float for RISC-V | in the app (`-lgcc` with `-r`), so one `.ELF` runs on both roots |
| C++ runtime for ARM guests | in `arm_sup` on Core 1, with the same names as the ARM root's OS |
| C++ runtime for RISC-V apps | in the RISC-V root's OS (native) and in `rv_sup` (guests); `rv_sup`'s libsupc++ and unwinder in flash at `0x102F0000`, its core in 8 KB of SRAM |
| RISC-V unwind tables | DWARF `.eh_frame`, registered per module by crtbegin; per-process lists, dropped at the process's end |
| guest `new` / `delete` | in the supervisor, on the slot heap; nothing goes to Core 0 |

# 16. Not done

- **A sorted frame-table lookup in `rv_sup`:** throws in RISC-V guests
  search linearly (9.11).
- **Smaller RISC-V files:** libgcc's soft float built without relaxation
  (about a third of the file), or a `printf` without `%f` for apps that do
  not need it.
- Section 9 of `elf_combinations.md` lists every limit with its cause and
  how it could be lifted.
