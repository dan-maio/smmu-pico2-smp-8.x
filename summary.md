---
title: "RP2350-UnixMixt no-PSRAM Pico 2 / WeAct: TLB, SMMU, shared apps, code in flash"
subtitle: "Summary of the no-PSRAM port: code and libraries run from flash, big data in VMEM, fixed-VA shared libraries, streamed SCL relocation"
date: "22 December 2026"
---

> **Pico 2 / WeAct port note:** This design/reference document was
> imported from the upstream PSRAM dyn-share-stream_reloc tree. In this
> repository the active profiles are no-PSRAM Pico 2 (4 MB flash) and
> WeAct RP2350B (16 MB flash); see [`README-PICO2.md`](README-PICO2.md)
> and `docs/code_organization_and_build.md` for current profile values
> (48 SRAM L2 tables/96 KB, 32 MB window, 24 KB SRAM cache globals,
> streamed flash app cache on both, 4 MB fixed shared-VA window at
> `0x61B00000`–`0x61EFFFFF`).


# 1. What this tree is

`/home/dan/Downloads/PICO2/mmu-pico2` (branch `code-in-flash`) is
the copy of the RP2350-UnixMixt dyn-share tree with **SMMU-aliased,
fixed-virtual-address shared libraries** plus **streamed SCL relocation**:
apps and libraries are measured and relocated from a `byte_source` (the FAT
file or cached flash `.lib` copy), one chunk at a time, directly into the
final flash extent (SCL patch 0007: `measure_split_set_no_init` /
`load_split_set_stream_no_init`). On both no-PSRAM profiles the streamed
flash app store is the only way to run an app (code XIP, globals in the
24 KB SRAM cache region): app and library files stay on the SD card until
`exec` links them into flash, and big data lives in VMEM
(`docs/big_code_and_data.md`). There is no RAM loader.

The same C++ OS source (`tests/rp2350-unix-lite/main.cpp`) boots as either:

- **ARM root:** 2 × Arm Cortex-M33 SMP, with Core 1 switching to Hazard3
  RISC-V to run RISC-V guest apps (`rv_sup`); or
- **RISC-V root:** 2 × Hazard3 RV32 SMP, with Core 1 switching to Cortex-M33
  to run ARM guest apps (`arm_sup`).

Apps and libraries are **ELF relocatable objects (`ET_REL`)**. The OS places,
links and relocates them at `exec` time with the patched SCL `scl::reloc`
loader. Apps are `.elf` files; libraries are `.lib` files discovered by
undefined symbols.

## Current build facts

| Item | Current value |
|---|---|
| Boards / clocks | `pico2`: standard Pi Pico 2 (RP2350A), 4 MB flash; `weact-rp2350`: WeAct RP2350B, 16 MB flash; both 520 KB SRAM, no PSRAM, 250 MHz, microSD SPI0 GPIO16–19 12 MHz, UART0 GPIO0/1, LED GPIO25, optional 1 GB SD swap |
| Parallel processes | at most 3 `pico2` / 5 WeAct (`max_procs`, a cap on dynamic admission); defaults 8/4/2 KB vs 12/6/3 KB; `uos_threads_per_proc` 1 / 2 |
| VRAM window | 32 MB `0x60000000`–`0x61FFFFFF`: 27 MB private/general + 4 MB fixed shared-VA `0x61B00000`–`0x61EFFFFF` + 1 MB SHM `0x61F00000`–`0x61FFFFFF` (ASID 0) |
| Page tables | 48 × 2 KB = 96 KB in SRAM (`l2_tables=48`; 32 for window + L1/VMA tables) |
| SRAM arena | `pico2`: 224 KB ARM (56 × 4 KB frames when the pool is empty) / 192 KB RV (48); WeAct: 224 / 192 KB (56 / 48); floor 64 KB (16 frames), the rest is the process pool |
| SRAM pools / cache globals | 160/128 KB pico2, 160/128 KB WeAct; 24 KB SRAM cache-globals region; 32 KB swap bitmap |
| PSRAM | **none** (`PICO2_NO_PSRAM=1`); PSRAM keys retained only for validation |
| Flash app store | `pico2`: 1 MB at `0x10300000`–`0x103FFFFF` (streamed app cache, `.lib` cache, shared units; data files off); WeAct: 12 MB at `0x10400000`–`0x10FFFFFF` (plus data files on) |
| Seeded files (default `APPS=all`; `--all` adds `bigcpp` + 3 libraries per ISA, `guard` and `files`: 76) | **64 files**: 14 built-in apps + 6 mat/smp_mat solvers + 2 `shm_cpp` apps + 16 shared-library test apps + 26 `.lib` fixtures (13/ISA); `README.TXT` separate |
| Kernel image ends (64 seeds) | `pico2` ARM `0x100fd9d0`, RV `0x101106b8`; WeAct ARM `0x100fe4d0`, RV `0x10111228`; `rv_sup_xip` at `0x102F0000` (64 KB slot) |
| Link headroom | `pico2` ARM spare 16,544 B (`__StackTop` `0x20077f60`), RV heap 53,552 B (assert ≥46 KB); WeAct ARM 16,392 B (`0x20077ff8`), RV heap 53,424 B |
| `rv_sup` / `arm_sup` | `rv_sup.bin` 6,308 B SRAM at `0x2007C000`; `rv_sup_xip.bin` 34,100 B at `0x102F0000`; `arm_sup.bin` ~19 KB (19,272 B pico2 / 19,280 B WeAct) at `0x2007A000` (20 KB slot) |
| Host portability gate | 44 passed, 0 failed (includes the `huge` fixture) |
| Board validation | Pico 2 (4 MB) boot self-test with `--all`: ARM 173 / 0, RISC-V 173 / 0;
  WeAct RP2350B (16 MB): `mux.py --test` 19/19 on both roots;
  `test-shell.py` 46 pass / 0 fail on both roots (the fixed-VA
  `.unix_share` library-template bug, `sb`/`sh-cppsh`/`cb`/`shx`, was
  fixed on this branch: `cache_build` staged the data template through a
  non-existent PSRAM library-window address on no-PSRAM boards; it now uses
  a SRAM block); every other shell/FAT32/app/SHM/vmem check passes
  (default 64 seeds) |
| SCL stream patch | `patches/SCL-shared-new/0007-reloc-streamed-split-set.patch`; `MAX_SECTIONS = 64` |
| Large-app fixture (`huge`) | `tests/rp2350-unix-mixt/huge/`: 8,000 functions + 32,768-word table; loaded ~306,944 B ARM / ~363,614 B RV; files 587,388 B / 687,192 B; **not in default seed** (build with `make`, copy both ELFs to FAT32 or seed with `--app`; `--push` cannot transfer them; `test-shell.py` runs both only if `huge-arm.elf` is on card) |

# 2. TLB and SMMU: the software MMU

The RP2350 has **no hardware MMU** and no hardware SMMU. `libtlb_smmu`
creates a software MMU by turning the 32 MB VRAM window
`0x60000000`–`0x61FFFFFF` into a protection trap window:

- **ARM root:** ARMv8-M MPU regions mark the window no-access; any load,
  store, FPU access or exclusive access raises `MemManage`.
- **RISC-V root:** a NAPOT PMP entry (applied to M-mode too) marks the window no-access;
  accesses raise load/store access faults (`mcause = 5` / `7`).
- **Guests:** Core 1 runs the guest ISA under a small supervisor
  (`rv_sup` on the ARM root, `arm_sup` on the RISC-V root). The supervisor
  catches the guest trap, decodes/emulates or forwards the access through
  the 1 KB mailbox at `0x2007F000` to the `guest-proxy` thread on Core 0.

## Fault handling and address translation

1. The fault handler decodes the faulting instruction (load/store, width,
   virtual address, PC).
2. It takes RP2350 SIO spinlock 31 and looks up `(ASID, VPN)` in the
   per-core **32-entry, 2-way set-associative Soft-TLB** in SRAM.
3. On a Soft-TLB miss it walks the process's **2-level page tables**:
   - L1 directory (1.5 KB, one 2 KB table slot) and VMA table are allocated
     on demand from the 48-table (96 KB) SRAM page-table pool; up to 85 VMAs
     per space (one 2 KB table) are available;
   - L2 page tables are 2 KB each (256 × 8 B PTEs) from that shared SRAM
     pool (32 tables reserved for the 32 MB window, rest for L1/VMA
     tables), allocated lazily on first touch.
4. On a non-resident page it takes a 4 KB resident SRAM arena frame and
   fills it:
   - `ANON`: zeros on first touch;
   - swap: reads back from SD cold swap (no PSRAM tier);
   - `DIRECT`/`COW`: copies from flash files or library templates;
   - a write to a private read-only/direct page creates a private copy.
5. It inserts the mapping in the Soft-TLB, emulates the original memory
   access in the SRAM frame, advances PC, and returns.

The Soft-TLB is tagged with a 16-bit ASID, so context switches do not flush
it. All page-table mutations run under SIO spinlock 31 and clear stale
entries directly in **both cores'** SRAM Soft-TLBs (**zero-IPI shootdown**).
A Soft-TLB hit costs about **2.1 µs**; a full page-table walk costs about
4 µs.

## Memory backing tiers and SRAM arena

| Tier | Backing | Current size/role |
|---|---|---|
| 1 | SRAM arena frames | Shared with the process pool; TLB keeps at least 64 KB (16 frames), up to 56 Pico 2 ARM / 48 Pico 2 RV / 56 WeAct ARM / 46 WeAct RV frames when the pool is empty |
| 2 | microSD raw swap | Optional Partition 2, 1 GB (~1.16 ms read / ~2 ms write per 4 KB page) |

Clock-LRU eviction picks victims; dirty pages go to SD cold swap. There is
no PSRAM fast tier (the upstream PSRAM board design is reference only). The
process pool can borrow SRAM from the TLB frames down to the 64 KB floor,
and returned pool blocks give frames back. `free` reports frames, pool,
`Frame chk` consistency and swap counters.

Apps use VRAM explicitly with `mmap`, `sys_vmalloc`, `sys_vread` /
`sys_vwrite` and `.vram_bss`; large C++ allocations (`new[] >= 8 KB`) also
go through `tlb_vmalloc_global()` with guard pages. **Code never runs from
VRAM** — only data/emulated accesses use it.

## Fixed-VA shared-library window

The top 1 MB of VRAM is the existing global POSIX SHM region
(`0x61F00000`–`0x61FFFFFF`, ASID 0). The 4 MB immediately below it is
reserved for globally shared libraries:

- `TLB_LIB_FIXED_BASE = 0x61B00000`;
- `TLB_LIB_FIXED_SIZE = 4 MB`;
- `TLB_LIB_FIXED_END = 0x61F00000`;
- `TLB_MAP_LIB` is bit 7 of the mapping flags (`tlb_smmu/include/tlb_smmu/posix.h`).

`tlb_vma.c` skips this range in the automatic VA allocator (auto `mmap`
gets 27 MB + 4 MB fixed + 1 MB SHM = 32 MB) and rejects mappings that
overlap the window unless `TLB_MAP_LIB` is set. Page `0x61B00000` holds the
per-process `__unix_sys` API pointer word; library data allocations begin
at `0x61B01000` and move upward, page-aligned.

# 3. Shared apps and shared libraries

An app is an `.ELF` relocatable file with `main(argc, argv)` via libunix
`crt0`; a library is an `.lib` relocatable file with no crt0/main. Exports
are a library's own defined globals; imports are its undefined symbols.
`exec` discovers libraries from the app's missing imports and builds the
dependency closure (the ISA `.lib` files listed dynamically, at most
15 libraries used; cycles are grouped into one unit).

## Per-app, per-slot, and global fixed-VA libraries

| Library kind | Where linked | Code | Writable globals | Store entry |
|---|---|---|---|---|
| Per-app (imports the app or depends on one) | With the app in one `FK_APP` group | Flash XIP with the app | App globals block: 24 KB SRAM cache region on no-PSRAM (upstream PSRAM Cache Data) | `FK_APP` |
| Ordinary shared self-contained library (no-PSRAM profiles) | Linked with the app in its `FK_APP` extent | Flash XIP extent | App's 24 KB SRAM cache-globals block (fresh per exec) | `FK_APP` (+ `FK_LIBFILE` raw file) |
| Ordinary shared library (upstream PSRAM build, reference) | Once per process slot (`FK_LIBUNIT`) | Flash XIP extent | Slot's 64 KB PSRAM library window | `FK_LIBUNIT` |
| `.unix_share` self-contained shared library | Once globally per ISA (`FK_LIBSHARE`) | Flash XIP extent | Private CoW VRAM pages at fixed `share_va` in `0x61B01000+` | `FK_LIBSHARE` |

The `.unix_share` marker is a non-empty ELF section emitted in a source
library:

```c
__attribute__ ((section (".unix_share"), used))
static const char marker[] = "unix-smmu-share-1";
```

The loader marks a unit for the fixed-VA path only when all its members
are shared, marked, and every imported unit is also fixed-VA. An
app-importing or mixed unit stays on the per-app path. On the no-PSRAM profiles every other library is linked with the app into
its flash copy (there is no library window).

### How a fixed-VA shared library runs

1. **Link once globally:** `unit_get()` allocates `share_va` page-aligned
   from `0x61B01000`, avoiding live `FK_LIBSHARE` entries, and measures
   then streams the unit with SCL `measure_split_set_no_init` /
   `load_split_set_stream_no_init`:
   - code runs at its new flash extent address (XIP), streamed there in
     4 KB sectors without a full code buffer;
   - data runs at fixed `share_va`;
   - exports are streamed after the code; `__unix_sys` resolves to the fixed
     `0x61B00000` word.
   The extent stores the object header, streamed code + sorted unwind +
   streamed export table with fixed addresses, and a **page-aligned
   zero-padded initial data template**. Data is staged in a temporary SRAM
   block (or upstream PSRAM slot window when it fits); the fixed-VA window
   itself remains 4 MB.

2. **Cache entry:** an app receives a global cache entry (`slot = 0`) when
   all its shared units are `FK_LIBSHARE` (all no-PSRAM apps); upstream
   `FK_LIBUNIT` per-slot units bind `FK_APP` to a slot. `has_lib_hdr`
   records whether `lib_hdr_t` is in the slot window or the app's globals
   block (24 KB SRAM cache region on no-PSRAM; PSRAM Cache Data upstream).

3. **Launch:** after `tlb_space_init`, `share_map_process()` maps each
   unit's `share_va` range with
   `TLB_MAP_FIXED | PRIVATE | DIRECT | LIB` from the flash template, maps
   the `0x61B00000` page `ANON`, and patches `__unix_sys` with `tlb_write`
   (OS table for native, guest supervisor table for a guest). ARM exidx
   registration is refcounted across processes; `tlb_space_destroy`
   releases fixed-VA pages, swap and VMAs at process exit.

4. **Runtime cost:** code and branches run at flash XIP speed, but every
   read/write of a library global traps in the SMMU (~2.1 µs on a native
   Soft-TLB hit; guest accesses add a mailbox RPC; page-in/swap adds
   more). Writes are private CoW pages; evictions swap like other VRAM
   pages. Use this flavor for cold or state-light libraries, not libc or
   hot state.

Test fixtures in the tree:

- `shc` (`libs/shared/shc.c`): C library with a global initialised to 7
  and `shc_sum`, `shc_bump`, `shc_addr`; carries `.unix_share`.
- `cppsh` (`libs/libcppsh/src/widget.cpp`): C++ library with a
  constructor, vtable, `new`/`delete` and a static table; carries
  `.unix_share`; tested by `sh-cppsh-arm.elf`/`sh-cppsh-riscv.elf`.
- `shx` (`libs/shx.c`): checks the fixed address and per-process state.
- `sb`: uses ordinary `shp` + fixed-VA `shc`; `cb`: uses per-app `cbk` +
  fixed-VA `shc`; `sa`: uses ordinary `shp`/`shq`.

### One copy of the library, many app users

“One copy of a library, many app users” means **one copy of the library's
code, but one private copy of its writable variables per process**. This
applies to a marked `.unix_share` library (`FK_LIBSHARE`), for example
`shc-arm.lib`:

```text
FLASH — one FK_LIBSHARE entry per ISA
  code + read-only data:  shc_sum, shc_bump, shc_addr   (XIP, fixed address)
  sorted unwind table
  export table:           names -> fixed code/data addresses
  data template:          s_base = 7, ...               (page-aligned, read-only source)
  share_va = 0x61B01000
  share_bytes = 4096
```

There is one entry for ARM (`shc-arm.lib`) and one for RISC-V
(`shc-riscv.lib`); it is not tied to a slot. Its code, export table and
initial data template are stored once. `share_va` is allocated once
(`0x61B01000`, then `0x61B02000`, ...).

Each app has its own process address space (`tlb_space_t`) with its own
ASID and page tables. At launch, `share_map_process()` maps the same fixed
virtual address in each process:

```text
Process A (ASID 7)                     Process B (ASID 8)

0x61B00000 -> A's __unix_sys page       0x61B00000 -> B's __unix_sys page
0x61B01000 -> A's private SRAM frame    0x61B01000 -> B's private SRAM frame
              (copy of template)                    (copy of template)
```

When `shc_bump()` reads or writes `s_base`:

1. The access to `0x61B01000` traps in the SMMU because it is in VRAM.
2. The trap handler knows the current process/ASID.
3. It walks that process's page tables and finds **that process's** page
   frame.

So A and B both see virtual address `0x61B01000` and run the same `shc`
code from flash, but each starts `s_base = 7` in a private page. A's
`shc_bump()` changes only A's page to 8; B still has 7. The first write
creates a private copy-on-write page from the shared flash template. The
`0x61B00000` page is also private per process: Core 0 writes the native OS
API pointer there, or the guest supervisor pointer for a guest app.

Many apps can use the same entry. In the self-test, `sb-arm.elf` uses
ordinary `shp` + global fixed-VA `shc`, `cb-arm.elf` uses per-app `cbk` +
global fixed-VA `shc`, and `shx-arm.elf` uses global fixed-VA `shc`. All
three app cache entries point at the same `FK_LIBSHARE` entry for
`shc-arm.lib`. If they run concurrently, all three execute `shc` code from
the same flash extent, but each process gets its own `0x61B01000` data page
in its own address space and fresh `s_base = 7`.

The `FK_APP` cache entry for an app whose shared units are all
`FK_LIBSHARE` is global (`slot = 0`) because the library entry is not tied
to a slot; the app's own globals live in its 24 KB SRAM cache block on
no-PSRAM (upstream PSRAM Cache Data). Only one instance of the same cached
app runs from its flash entry at a time; a second concurrent instance gets
its own flash copy. The shared library entry itself remains common. The
`FK_LIBSHARE` entry stays pinned while any live process references it, so
`lib rm` or eviction does not remove the code/template while an app still
maps it.

| Thing | Copies |
|---|---|
| Raw `.lib` file | one `FK_LIBFILE` per file/ISA |
| Marked library code, export table, unwind table | **one** `FK_LIBSHARE` per ISA, shared by all apps/slots |
| Initial library data template | **one** in that flash extent |
| Fixed virtual address `share_va` | same numeric VA in every process |
| `__unix_sys` page at `0x61B00000` | one private page per process |
| Writable library globals (`.data`/`.bss`) | **one private CoW page set per process** |
| App's own code/cache entry | `FK_APP`; global slot 0 on no-PSRAM profiles (slot-bound only for upstream `FK_LIBUNIT`) |
| App's own globals | private 24 KB SRAM cache-globals block per cached app (upstream PSRAM Cache Data) |

**Key sentence:** the code and initial template are shared; the virtual
address is fixed; the writable state is private per process.

A new concurrent test exercises this with two different apps: for each ISA
it spawns `cb` (per-app `cbk` + global `shc`) together with `shx` (global
`shc`), then waits for both; both must report `0 check(s) failed` while
mapping the same fixed-VA `shc` entry in their own address spaces. This is
checked in `test-shell.py` (the full self-test has it too, but the no-PSRAM
lean boot does not run it).

### Where the `.unix_share` marker goes, and why it is opt-in

Put the marker in **one source file of the library** (any member compiled
into the `.lib`; not in the app). The linker scripts keep `.unix_share` in
the relocatable library, and the loader checks only that the `.lib` has a
non-empty `.unix_share` section:

```c
/* e.g. libs/shared/shc.c or libs/libcppsh/src/widget.cpp */
__attribute__ ((section (".unix_share"), used))
static const char marker[] = "unix-smmu-share-1";
```

A C++ library with several source files needs the marker in only one of
them; the linker merges the section into the `.lib`. The loader still
requires every member of the unit to be marked and all imported units to
be fixed-VA; if one dependency stays ordinary/app-linked (upstream:
per-slot), the dependent unit stays ordinary too.

The flavor is opt-in because it is not free or universal:

- every writable library global access traps in the SMMU (~2.1 µs native
  hit; more on page-in/swap; guest accesses add a mailbox RPC), so `libc`,
  `printf`, `malloc`, `errno` and hot C++ state are poor candidates;
- libraries importing app symbols (`cbk`) cannot use one global link for
  all apps, and libraries depending on unshared/legacy units stay
  app-linked (upstream: per-slot);
- `thread_local` / `__thread` has no loader support;
- marked units share the 4 MB fixed-VA window (`0x61B00000`–`0x61EFFFFF`),
  and C++ metadata or constructors at fixed VAs are read through trapped
  accesses;
- on no-PSRAM profiles ordinary libraries are already linked into the app's
  flash extent; on upstream PSRAM per-slot units share code with fast
  globals, so only cold, state-light self-contained libraries should opt in.

Current marked fixtures: `shc` (C mutable state) and `cppsh` (C++
constructor/vtable/new). Both pass on ARM and RISC-V native/guest builds
(WeAct validation 19/19 mux and 48/48 shell on all four profile/root
images).

## Flash app store and cache behavior

The app store is **1 MB at `0x10300000` on `pico2`** (data files disabled)
or **12 MB at `0x10400000` on `weact-rp2350`** (data files enabled), using
two 16 KB directory copies (253 usable × 64 B entries + superblock with
per-sector CRC32; 4 KB aligned extents; last sector scratch). Entry kinds:
`FK_APP`, `FK_DATA` (WeAct only), `FK_LIBFILE`, `FK_LIBUNIT` (upstream
PSRAM only), `FK_LIBSHARE` (global fixed-VA).

- Cache hit: checks app identity, OS build id, library file CRCs and unit
  generations; copies globals from the extent into the 24 KB SRAM
  cache-globals block on no-PSRAM (upstream: per-slot unit globals into the
  PSRAM window; fixed-VA units copy nothing, mapped at launch).
- Cache miss: opens the app as a FAT `byte_source`, measures the app group
  and missing units, and streams relocated code and exports directly into
  the flash extent (SCL `measure_split_set_no_init` /
  `load_split_set_stream_no_init` -> 4 KB sector sink); only writable
  sections and the small streaming/exidx workspace use the 24 KB SRAM
  cache-globals region / pool workspace. The extent and directory entry are
  written through the SRAM flash writer (Core 1 parked per XIP-off sector).
- Eviction when full drops oldest unused entries: cached apps, library file
  copies, units (a dropped unit also drops bound apps).
- **Stale-entry cleanup:** `g_build_id` includes the store object-header
  format tag (`dyn-share-objhdr-v5`). At boot, entries whose object header
  cannot be read with the current `flash_obj_hdr` layout or whose kind is
  unknown are dropped in one power-cut-safe directory commit before cached
  apps are counted. A clean store gets no boot-time flash write.

## Current limits of streamed loading

**SCL patch 0007 (`scl::reloc`):**

- **Fixed table sizes:** the loader is freestanding with no heap;
  `MAX_SECTIONS = 64` per module and `MAX_SET = 16` modules in one set
  (app + at most 15 libraries; `LIB_HDR_MAX = 16`). More is refused.
- **One contiguous code range:** the sink receives relocated code
  strictly at ascending, contiguous run addresses starting at `code_run`.
  It cannot scatter code across extents, back-patch bytes already emitted,
  or write in arbitrary order. The sorted `.ARM.exidx` table is appended
  after the code in that same range.
- **Caller-provided RAM workspace:** `stream_options.scratch` must be at
  least 32 B (larger means fewer sink calls), `exidx` scratch must hold
  8 B per unwind entry and be 4-byte aligned, and a RAM data area is still
  needed for writable sections (`.data`/`.bss`). `.ARM.exidx` is sorted in
  RAM, so its scratch grows linearly with the entry count.
- **Caller responsibilities:** no unwind registration, constructor run,
  transaction commit/rollback or store metadata is done by the loader.
  The OS registers/unregisters tables, runs constructors
  (`section_ranges`), writes store entries and rolls back on sink errors.
  A `module` keeps a `loader::byte_source*`; the source must stay valid
  while symbol or section queries are made afterwards.
- **Random-access sources only:** inputs implement `byte_source::read_at`
  and return `SHORT_READ` on gaps. SCL has no I/O cache; the OS supplies a
  FAT `byte_source` (cluster map, one sector cache, `s_fs_mtx`) or a
  flash-XIP `memory_byte_source`. Loads are serialized by the loader and
  filesystem locks.
- **Existing loader rules still apply:** non-PIC `ET_REL`, supported ARM
  or RISC-V relocation types only, no GOT/TLS; `app_elf.ld` must keep the
  section count within 64.
- **No RAM loader:** an app that cannot be linked into flash does not run
  (`exec: cannot run 'X' from flash: <reason>`).
- **Performance:** streaming removes the whole-code RAM staging, but ELF
  metadata/sections still pass through the source (measure + load) and
  are relocated chunk by chunk; large FAT reads pay SD/FAT-sector costs.
  No dedicated board timing benchmark for streamed loads is recorded yet.

**OS integration and storage:**

- **Flash app store:** 1 MB `pico2` / 12 MB WeAct shared by cached
  app/library extents, raw `.lib` copies, shared units (+ data files on
  WeAct) and scratch sector; two 16 KB directory copies of 253 usable
  entries; 4 KB extents. Eviction drops oldest unused entries (apps,
  library-file copies, units).
- **Cache capacity:** at most 48 cached app entries (`kMaxCachedApps`);
  globals live in the fixed 24 KB SRAM cache-globals region on both
  no-PSRAM profiles. Each running instance has its own flash copy (linked for its own globals
  block).
- **Streaming only removes code staging:** globals, heap, main/second
  stacks, FAT cache, SCL sink/scratch and exidx workspace still need SRAM.
  Defaults: pools 160/128 KB pico2 and 160/128 KB WeAct with a 64 KB TLB
  floor, 24 KB SRAM cache globals, 48 SRAM page tables (96 KB).
- **Current caps:** `max_procs` 3 `pico2` / 5 WeAct, guest tasks matched
  (mailbox max 11), 8 app terminals, closure at most 15 libraries, seeded
  `.lib` at most 1 MB, seeded app at most the app store (1 MB / 12 MB),
  and `xfer.py --push` at most 128 KB on both boards (board's free
  pool block may be smaller). Fixed-VA shared-library data remains limited
  to its 4 MB window and every writable data access still traps (~2.1 µs
  native hit).
- **Flash writes:** a cache miss erases/programs flash, parks Core 1 per
  XIP-off sector (up to ~81 ms sector erase measured) and can lose typed
  UART input. Cached code executes XIP from flash (slower on an XIP-cache
  miss than SRAM) and cannot execute from VRAM.
- **Validation:** host gate 43/43 (with `bigcpp`); Pico 2 (4 MB) boot
  self-test with `--all` (76 files): ARM 173 / 0, RISC-V 173 / 0, including
  `bigcpp` native and guest (`docs/big_code_and_data.md`). Before the
  code-in-flash change: WeAct RP2350B all four profile/root
  images boot and pass `mux.py --test` 19/19 and `test-shell.py` 48/48
  (default 64 seeds, so without `huge` on the card). Optional `huge`
  fixture source/ELF can be built with `make -C tests/rp2350-unix-mixt/huge`;
  it is not default seeded and no board pass with `huge` is recorded in the
  default 44-check runs. `test-shell.py` runs both optional `huge` checks
  when `huge-arm.elf` is on the card.
- **User mode, first stage** (both roots, `exec -u` or `UNIX_NEEDS_USER`): a
  native app without privilege reaches only the flash, its own blocks and the
  window (`docs/TLB-SMMU-MIXT.md`, 6.4); `malloc` / `new`, `atexit` and a
  second thread work in it; the RISC-V stack guard catches an overflow at
  once. WeAct `--all` with these (26 December 2026): ARM 179 / 0, RISC-V
  180 / 0. Not yet: guests, C++ exceptions, the µOS++ API.

# 4. How it works: one app from SD card to exit

![Load, link and run workflow](docs/figures/app-load-link-run-workflow.svg){width=100%}

![exec and shared-library flow](docs/figures/shlib-flow.svg){width=100%}

1. **`exec [-u] [-l LIB]... APP.ELF [args]`** (shell command or `spawn`;
   `-u`: user mode, native apps; `-l`: the library files searched first,
   `docs/libraries.md`): choose a free
   process slot (`max_procs` 3 `pico2` / 5 WeAct); open the `.elf` as a FAT
   stream source (no whole-file RAM copy on the cache path); read
   `.unix_needs` (`UNIX_APP_NEEDS`) for stack/heap/thread-stack/flags.
   The file is never read whole into RAM.
2. **Validate and classify:** ELF magic/`e_machine` (ARM 40 or RISC-V
   243) decides native vs guest; unsupported files are refused.
3. **Library discovery (`lib_scan`):** scan `.lib` files of the app's ISA
   on FAT32, follow undefined symbols to build the closure, classify each
   library as per-app vs shared and (for shared) per-slot vs fixed-VA
   using the `.unix_share` section and dependency graph; group cycles into
   units.
4. **Cache lookup / build:**
   - lookup an `FK_APP` entry for the slot (or global slot 0 when all
     shared units are `FK_LIBSHARE`) by file size/CRC/ISA/build id and
     library/unit keys;
   - hit: set up runtime pointers/header, copy globals into the 24 KB
     SRAM cache-globals block (upstream: per-slot unit globals into PSRAM
     window);
   - miss: measure and stream units and app + per-app libraries with SCL
     `scl::reloc` (`measure_split_set_no_init` /
     `load_split_set_stream_no_init`), writing code and exports directly
     through the flash transaction and keeping globals in the 24 KB SRAM
     cache block (upstream: slot window/PSRAM Cache Data); commit the
     directory copy last.
5. **Launch (`proc_launch`):** create `tlb_space_t` (ASID, L1/VMA tables
   from the 48-table SRAM pool), allocate a pool block for heap + main
   stack from the shared arena;
   for fixed-VA units call
   `share_map_process()` after `tlb_space_init`; set up `lib_hdr_t`
   (`__unix_sys`, constructors/destructors, ARM exidx ranges), patch the
   native or guest API table, and start:
   - native app: µOS++ thread (unpinned, runs on either core);
   - guest app: Core 0 fills a mailbox task slot, Core 1 runs the guest
     supervisor and app.
6. **Run:** libraries' constructors run in dependency order before the
   app's `main`; destructors run in reverse at exit. Guest syscalls and
   VRAM traps go through the mailbox to `guest-proxy` on Core 0.
7. **Exit / kill:** destructors, unwind-table release (ARM exidx refcounts
   and RISC-V frame lists), `tlb_space_destroy` frees VRAM pages/swap/VMAs,
   pool blocks return to the arena; flash entries and the app's 24 KB SRAM
   cache-globals block remain for reuse.

# 5. How to build now

Prerequisites (once):

```sh
cd /home/dan/Downloads/PICO2/mmu-pico2
xpm install                # pinned ARM GCC, RISC-V GCC, OpenOCD in xpacks/.bin
scripts/clone-deps.sh      # fetch µOS++ IIIe SMP and SCL clones into build/xpacks
```

Build all four profile/root images:

```sh
cmake --preset arm         && cmake --build --preset arm -j4
cmake --preset riscv       && cmake --build --preset riscv -j4
cmake --preset weact-arm   && cmake --build --preset weact-arm -j4
cmake --preset weact-riscv && cmake --build --preset weact-riscv -j4
```

Build outputs:

- `pico2` ARM: `build/arm/rp2350-unix-lite.elf`; RISC-V:
  `build/riscv/rp2350-unix-mixt-rv.elf`;
- `weact-rp2350` ARM: `build/weact-arm/rp2350-unix-lite.elf`; RISC-V:
  `build/weact-riscv/rp2350-unix-mixt-rv.elf` (each with `.map`).

Run the host-Linux portability/logic gate (apps, libraries, shims):

```sh
make -C tests/rp2350-unix-mixt/host test
# expected: Host tests: 44 passed, 0 failed
```

Regenerate docs figures/PDFs if docs change (`docs/build-pdf.sh`; commit
the PDFs whose Markdown changed, restore the others).

Configuration lives in `os_config.json` (`pico2`) and
`os_config-weact-rp2350.json` (WeAct), read by `cmake/os-config.cmake`,
which validates values and writes `build/<preset>/gen/os_config.h`. Key
values: `frames_kb = frames_min_kb = 64`, `max_procs`/`guest_max_tasks`
at most 3 (`pico2`) or 5 (WeAct), pools 160/128 KB (pico2) or 160/128 KB
(WeAct), 48 SRAM page tables (96 KB), 32 MB window, 24 KB SRAM cache
globals, app store 1 MB `0x10300000` (pico2, data files off) or 12 MB
`0x10400000` (WeAct, data files on); PSRAM keys unused.

# 6. How to run and test

`shell.sh` builds/flashes/talks to the board (serial port auto-detected via
`/dev/serial/by-id/*Raspberry_Pi_Debug_Probe*`; default `/dev/ttyACM0`;
OpenOCD pinned to that probe, `2e8a:000c`).
Board default profile `pico2`; select WeAct with `--board weact-rp2350`.

```sh
# Flash and open the interactive serial shell
./shell.sh --board weact-rp2350 --root arm
./shell.sh --board weact-rp2350 --root riscv

# Build, flash, and run the two automated board test suites on all four
./shell.sh --board pico2 --root arm --test
./shell.sh --board pico2 --root riscv --test
./shell.sh --board weact-rp2350 --root arm --test
./shell.sh --board weact-rp2350 --root riscv --test

# Attach tests to an already-running board without reflashing
./shell.sh --test

# Flash/run with all seeded files (--all: the 64 defaults + bigcpp and its libraries, 72)
./shell.sh --board weact-rp2350 --root arm --all
./shell.sh --board weact-rp2350 --root riscv --all

# Split-screen multiplexed terminal
./shell.sh --board weact-rp2350 --root arm --mux
./shell.sh --board weact-rp2350 --root riscv --mux

# One command on the running board
./shell.sh --cmd "free"
./shell.sh --cmd "lib ls"

# Push a single file over the serial line (no reflash; `rx` buffers it in
# the largest free SRAM-pool block: cap 128 KB on both boards)
./shell.sh --push tests/rp2350-unix-mixt/libs/shx-arm.elf

# Optional huge fixture (NOT in the default 64-file seed): build it, then
# either copy both ELFs to the FAT32 card root with a card reader or embed
# with --app (reflash; changes image ends). --push cannot transfer them.
make -C tests/rp2350-unix-mixt/huge
./shell.sh --board weact-rp2350 --root arm --all --test   --app "$PWD/tests/rp2350-unix-mixt/huge/huge-arm.elf"   --app "$PWD/tests/rp2350-unix-mixt/huge/huge-riscv.elf"
```

The board tests are:

1. `mux.py --test` — dynamic windows, SMP exec/kill, SHM ring, headless
   quiet app, keyboard input for a window, all frames free, 0 SD errors;
2. `test-shell.py` — shell/FAT32 commands, apps, `vtest`, `ps`, `free`,
   line editing, `shm_cpp` pair, the 14 shared-library/multi-library app
   runs including `sa`, `sb`, `sh`, `cb`, `shx`, `myl`, `pc` for both ISAs,
   and two concurrent `cb` + `shx` pairs on the same fixed-VA `shc` entry.

## Shared-library demonstration on the board

After booting with `--all` (or `--test`):

```text
rp2350-arm:/# lib ls
rp2350-arm:/# exec shx-arm.elf
rp2350-arm:/# wait
rp2350-arm:/# exec shx-riscv.elf          # RISC-V guest via Core 1 on ARM root
rp2350-arm:/# wait
rp2350-arm:/# exec sb-arm.elf             # ordinary shp + fixed-VA shc
rp2350-arm:/# wait
rp2350-arm:/# exec cb-arm.elf             # per-app cbk + fixed-VA shc
rp2350-arm:/# wait
```

On the RISC-V root use `shx-riscv.elf`/`sb-riscv.elf`/`cb-riscv.elf`
natively and `shx-arm.elf`/etc. as ARM guests. `exec shx-arm.elf` prints
checks for the fixed VA in `0x61B00000`–`0x61EFFFFF`, fresh per-process
state and `0 check(s) failed`; `lib ls` lists global fixed-VA entries such
as `shc-arm.lib` (`0x61b01000`, 4096 B) and `shc-riscv.lib`
(`0x61b02000`, 4096 B), plus cached `.lib` files. To force a relink:

```text
rp2350-arm:/# lib rm shc-arm.lib
rp2350-arm:/# exec shx-arm.elf
rp2350-arm:/# wait
```

The next `exec` prints the fixed-VA link line and creates a new global
`FK_LIBSHARE` entry.

## Current verification status (25 December 2026)

- Local builds: all four presets (`arm`, `riscv`, `weact-arm`,
  `weact-riscv`) build with no warnings; host portability gate
  `44 passed / 0 failed`.
- Code health (this branch `nemotron`): fixed RP2350 silicon addresses
  (ARCHSEL, ARCHSEL_STATUS, UART0 DR/FR/RXFE) centralized into
  `tests/rp2350-unix-lite/platform.h`, replacing duplicated literals in
  `main.cpp` (verified behavior-identical: all four ELF sizes unchanged); a
  runtime stack-overflow guard was added to `proc_reap_slot` (warns when an
  app clobbers its stack-bottom magic); the `crc32_ieee` forward declaration
  was reviewed and kept (it is required: used before its definition); and
  `cache_build` was fixed so `FK_LIBSHARE` fixed-VA library data templates
  are staged through a SRAM block (`share_extra`) instead of the PSRAM
  library-window address (`LIB_WINDOW_BASE = 0x11100000`, which does not
  exist on no-PSRAM boards) — this resolved the `shc_sum` reads-0-instead-of-7
  fixed-VA shared-library failures on the weAct port.
- WeAct RP2350B board validation (16 MB flash, `--all` + bigcpp):
  - ARM root: `mux.py --test` 19/19 pass; `test-shell.py` 46 pass / 0 fail.
  - RISC-V root: `mux.py --test` 19/19 pass; `test-shell.py` 46 pass / 0 fail.
  - Previously all 10 `test-shell.py` failures were in fixed-VA
    (`.unix_share`) shared-library tests (`sb`, `sh-cppsh`, `cb`, `shx`,
    both ISAs): `shc_sum` read 0 instead of 7 because `cache_build` staged
    the fixed-VA library data template through the PSRAM library-window
    address (`LIB_WINDOW_BASE = 0x11100000`, which does not exist on the
    no-PSRAM weAct port). Fixed on this branch by staging the template
    through a SRAM block (`share_extra`) for `FK_LIBSHARE` units; the
    boot self-test and every other shell/FAT32/app/SHM/vmem check pass.
- Since the code-in-flash change a standard 4 MB Pico 2 runs the boot
  self-test with `--all` (76 files): ARM 173 / 0, RISC-V 173 / 0.
- Optional `huge` fixture: built by `make -C tests/rp2350-unix-mixt/huge`
  (8,000 functions / 32,768 table words; ~306,944 B ARM / ~363,614 B RV
  loaded; 587,388 B / 687,192 B files). It is not in the default seed;
  `test-shell.py` runs both when `huge-arm.elf` is on the card; a dedicated
  board pass with `huge` seeded is not recorded in the 48/48 baseline.

# 7. Where to look in the tree

| Path | Contents |
|---|---|
| `tests/rp2350-unix-lite/main.cpp` | OS kernel, shell, loader, flash store, guest switch, shared fixed-VA mapping, self-test |
| `tests/rp2350-unix-lite/platform.h` | RP2350 fixed silicon addresses (ARCHSEL, ARCHSEL_STATUS, UART0) used by main.cpp |
| `tlb_smmu/include/tlb_smmu/posix.h`, `src/tlb_vma.c` | fixed-VA constants, `TLB_MAP_LIB`, auto-VA reservation/overlap checks |
| `tests/rp2350-unix-mixt/libs/shared/shc.c`, `libs/libcppsh/src/widget.cpp`, `libs/shx.c` | `.unix_share` test libraries and fixed-VA test app |
| `docs/libraries.md` | shared-library build rules, fixed-VA flavor, store/cache behavior, fixtures |
| `PIC.md` | PIC/GOT/SCL analysis and §8.8 implementation notes for fixed-VA shared libraries |
| `scl-static.md` | `scl::static` / `scl::xip-static` instead of `scl::reloc` on the no-PSRAM boards; recommends a GOT inside `scl::reloc` |
| `patches.md` | the local patches: why each one exists, when it came, how `clone-deps.sh` applies them at each build. In this tree (µOS++ 8.1): kernel 3, RISC-V port 2, Cortex-M port 1 applied, kernel 6 and Cortex-M port 1 merged into µOS++ (`merged/`, history); SCL 7, common-elf-reader 1 history (14 when written: 6 µOS++, 7 SCL, 1 common-elf-reader) |
| `docs/figures/app-load-link-run-workflow.svg` | one-exec load/link/run workflow diagram  |
| `tests/rp2350-unix-mixt/huge/` | large-app fixture (>300 KB code, >500 KB file) for streamed relocation |
| `docs/figures/shlib-flow.svg`, `shlib-layout.svg`, `shlib-graph.svg` | shared-library flow, layout and test dependency graph |
| `README.md`, `docs/ABSTRACT.md`, `docs/TLB-SMMU-MIXT.md` | full OS/docs reference and configuration tables |
| `diagrams/`, `docs/figures/`, `execution_steps_figures/`, `docs/build-pdf.sh` | memory maps, diagrams, workflow figures and PDF build pipeline |
