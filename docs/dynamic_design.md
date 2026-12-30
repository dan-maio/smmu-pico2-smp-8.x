---
title: "A really dynamic version: no fixed partitions, no fixed counts (analysis)"
subtitle: "Dynamic SRAM arena, process memory learning, library windows and guest tasks"
date: "22 December 2026"
---

> **Pico 2 / WeAct port note:** This design/reference document was
> imported from the upstream PSRAM dyn-share-stream_reloc tree. In this
> repository the active profiles are no-PSRAM Pico 2 (4 MB flash) and
> WeAct RP2350B (16 MB flash); see [`README-PICO2.md`](../README-PICO2.md)
> and `docs/code_organization_and_build.md` for current profile values
> (48 SRAM L2 tables/96 KB, 32 MB window, 24 KB SRAM cache globals,
> streamed flash app cache on both, 4 MB fixed shared-VA window at
> `0x61B00000`–`0x61EFFFFF`).
>
> **Scope of the numbers:** this is an imported upstream analysis of a
> 16 MB-flash / 8 MB-PSRAM board. Where it states measured sizes, the
> current values below have been updated for the no-PSRAM `pico2` profile
> (default; ARM values unless noted, WeAct `weact-rp2350` differences in
> parentheses where relevant). Upstream PSRAM figures are kept only where
> marked as upstream history; they are not active configuration.

# 1. Goal

`micro-os-tlb-smmu-elf-opt` removed the fixed 44 KB slots: a process takes
one block of an SRAM pool sized from what it needs. But the memory is still
**cut into fixed parts at build time** (TLB frames, process pool, OS heap,
SRAM cache globals; upstream PSRAM areas), and most **counts are fixed**
(3 processes on `pico2` / 5 on WeAct, 6 upstream; 16 address spaces, 8
terminals, 16 libraries per app, up to 85 VMAs per table, ...). A part that is full fails
even when another part is empty.

A really dynamic version would have:

1. **No fixed partition of a memory.** SRAM is one resource (upstream also
   PSRAM); the frames, the processes, the OS's own data and the caches take
   from it at run time, and give back.
2. **No fixed count of objects.** Processes, threads, libraries, VMAs,
   terminals, guest tasks: as many as memory allows.
3. **Sizes learned, not declared.** The OS measures what an app used
   (stack, heap) and gives it that next time; `UNIX_APP_NEEDS` becomes a
   hint.

**The goal (yours, 18 December 2026): use memory well for processes of
very different sizes, so a big process can run beside small ones, as many
as fit.** Section 10 analyses exactly that, with today's numbers; the rest
of the document is the wider picture it draws from.

This document is an analysis: what is fixed in the starting point
(measured in this tree's code and images), what can become dynamic, what
cannot, what it costs, and in which order to do it. Several items have
since been implemented in this `-share` copy and are marked *Implemented*
inline and in §10.5; unmarked proposals remain analysis. Section 9 lists
the decisions that were open at the time.

# 2. Facts this rests on

| Fact | Consequence | Where |
|---|---|---|
| A VRAM access (`0x60000000`) traps and is emulated: about 2 µs, against a few ns for SRAM | code, stacks and hot data can never live in VRAM: the dynamic memory of a process stays **physically addressed** in SRAM (upstream: SRAM or PSRAM through the XIP cache) | `tlb_emulate.c`, `psram_flash_apps_design.md` §2 |
| There is no address translation for SRAM (or upstream PSRAM) | a block in use **cannot be moved**: no compaction; fragmentation can only be avoided, not repaired | the RP2350 |
| No PSRAM on `pico2`/`weact-rp2350` (`PICO2_NO_PSRAM=1`): 520 KB SRAM only; cached app/library code runs XIP from the flash app store, while globals live in the 24 KB SRAM cache region | the big physical memory for dynamic code/globals/heap/stack is the shared 520 KB SRAM; no PSRAM heap, library windows or fast swap tier | `os_config.json`, `os_config-weact-rp2350.json` |
| Upstream PSRAM only: 8 MB directly addressable through the 16 KB XIP cache (`0x11000000`), shared with flash code | upstream PSRAM held L2 tables, app code cache globals, library windows, heap and fast swap; slower than SRAM on cache misses | upstream `os_config.json` reference |
| A TLB frame is a cache of a VRAM page: it can be evicted (written to swap if dirty) | the frames are the one SRAM user that can **give memory back** on demand, at the cost of an eviction | `tlb_core.c` `frame_alloc_l` (clock) |
| Frames are taken inside the fault handler (`frame_alloc_l`, page-in) | the frame pool must never wait for memory there: reclaiming frames for other uses runs in a thread, ahead of time | `tlb_core.c` |
| The µOS++ free store is one region (`first_fit_top`, `_Heap_Begin`–`_Heap_Limit`) | a growing OS heap needs a memory resource that takes more regions (µOS++ allows replacing the default resource) | `startup.cpp`, `rp2350_uos_smp.cpp` |
| The boot order: the port's constructor sets up the free store; `main` sets up the frames and the pool | a single SRAM manager must exist before the free store, i.e. in that first constructor | `rp2350_uos_smp.cpp` |

## 2.1 SRAM today (`pico2` ARM root)

| Part | Size | Fixed by |
|---|---:|---|
| `.data` + hot code (to `.bss` alignment at `0x20007000`) | 26,016 B (`0x20000000`–`0x200065a0`) | the image |
| `s_sram` storage (TLB/pool arena) | 224 KB = 56 × 4 KB frames when the pool is empty | `frames_min_kb = 64` + `sram_pool_kb_arm = 160` = 224 KB |
| SRAM cache globals (`s_sram_cdata_storage`) | 24 KB (`0x2003F000`–`0x20045000`) | `flash_cache_globals_kb = 24`; active on both profiles |
| other `.bss` before `s_procs` (shared exidx regs, guest-proxy stack 4 KB, scan tables) | 7,024 B | source |
| `s_procs` (process table) | 64 B: 16 pointers; each descriptor (936 B) comes from the SRAM pool on admission (L1/VMA/L2 tables come from the shared 48-table SRAM pool, not PSRAM) | `MAX_PROC_SLOTS` (16) |
| other `.bss` after `s_procs` (96 KB SRAM page-table pool `g_l2_sram`, 32 KB swap bitmap, Core 1/guest stacks, `tlb_g`, cache/store/loader state) | 160,856 B (to `__bss_end__` `0x2006e008`) | source, 48 SRAM tables, `TLB_MAX_SWAP_SLOTS = 262144` (1 GB) |
| µOS++ heap | 32 KB (`0x2006e008`–`0x20076008`) | `unix.ld` |
| boot stack | 8 KB (`0x20076008`–`0x20078008`) | `unix.ld` |
| spare to `rv_sup` slot | 16,376 B (`0x20078008`–`0x2007C000`) | link assertion / `unix.ld` |
| top reserve: `rv_sup` 8 KB slot (uses 6,140 B) at `0x2007C000`, 4 KB gap, mailbox 1 KB at `0x2007F000`, guest stack 3 KB | 16 KB (to `0x20080000`) | `rv_sup.ld`, `unix.ld`, `rv_bridge.h` |

The 32 KB swap bitmap (1 bit per 4 KB slot, 1 GB max) stays in SRAM on the
no-PSRAM profiles. On `weact-rp2350` the ARM root has the same 224 KB `s_sram` storage (56 frames)
(floor 64 KB + pool 160 KB), the same 24 KB cache globals, and 16,216 B
spare (`__StackTop` `0x200780a8`); its ARM descriptors are 960 B because
`uos_threads_per_proc = 2`. The RISC-V roots have
`s_sram` storage 192 KB on `pico2` (48 frames idle; pool 128 KB) and
192 KB on WeAct (48 frames; pool 128 KB), the same 24 KB cache and 48 SRAM
page tables; µOS++ heap available above `.bss` is 49,584 B on `pico2`
(`_Heap_Begin` `0x2006de50` to `arm_sup` reserve `0x2007a000`; link asserts
≥ 48 KB) and 49,456 B on WeAct. `arm_sup` is 20,212 B `pico2` / 20,216 B
WeAct in its 20 KB slot `0x2007A000`; `rv_sup_xip` is 38,320 B in a 64 KB
slot at `0x102F0000`.

**So, of 520 KB SRAM, the large users are**: `s_sram` storage 224 KB (pico2 ARM;
192 KB pico2 RV / 224 KB WeAct ARM / 192 KB WeAct RV), the 24 KB SRAM
cache-globals region, the 48-table 96 KB page-table pool, the 32 KB swap
bitmap, the 32 KB OS heap and the 8 KB boot stack. At boot, while no app
runs, the pool's share of `s_sram` is empty and all arena frames belong to
the TLB; with a full 160 KB ARM pool the TLB keeps its 64 KB floor (16
frames).

## 2.2 PSRAM today: none on `pico2` / `weact-rp2350`

Both active profiles set `PICO2_NO_PSRAM=1`: PSRAM app area, PSRAM fast
swap tier, PSRAM heap and PSRAM library windows are compiled out (the JSON
PSRAM keys remain only for validation). The active layout instead has:

- a **32 MB VRAM window** (`0x60000000`–`0x61FFFFFF`) backed by a fixed
  **48 × 2 KB = 96 KB SRAM** page-table pool (`g_l2_sram`): 32 tables cover
  the 32 MB window (1 MB per L2 table), the rest hold per-space L1/VMA
  tables; SHM is the top 1 MB `0x61F00000`–`0x61FFFFFF` and the fixed
  shared-VA library window is 4 MB `0x61B00000`–`0x61EFFFFF`;
- a **24 KB SRAM cache-globals region** for cached app/ordinary-library
  globals and `lib_hdr_t` (streamed code itself is XIP in the app store);
- a flash app store of **1 MB at `0x10300000` on `pico2`** (data files
  disabled) or **12 MB at `0x10400000` on WeAct** (data files enabled);
- a 32 KB SRAM swap bitmap for the optional 1 GB microSD cold-swap
  partition (Partition 2), with no PSRAM fast tier.

Upstream PSRAM reference (not active): `0x11000000` held 512 KB L2 page
tables; 512 KB app area (first 256 KB link workspace + temporary stream
buffers, last 256 KB cached globals, `app_area_blocks` 96); library windows
6 × 64 KB (one per slot, `lib_area_kb` 512); PSRAM heap 1 MB (ARM root);
then the swap tier (5.5 MB ARM, 6.5 MB RISC-V). Upstream code streams into
flash (SCL patch 0007), so its first 256 KB was not a code-size cap.

# 3. Everything that is fixed today

Kinds: **P** a partition of a memory; **C** a count of objects; **A** a
per-process count; **S** a size given to a process; **X** fixed by
hardware or protocol.

| What | Value (current profiles; upstream in parentheses) | Kind | Where | Dynamic? |
|---|---|---|---|---|
| SRAM: floor + pool / OS heap | `pico2`: floor 64 KB + configured pool 160/128 KB  ARM/RV (arena 224/192 KB); WeAct: 160/128 KB (arena 224/192 KB); OS heap 32 KB ARM, 53,552 / 49,456 B available RISC-V | P | `os_config*.json`, `unix.ld` | yes (§5.1) |
| SRAM cache globals | 24 KB fixed storage on both profiles | P | `flash_cache_globals_kb` | bounded by `flash_cache_globals_kb` |
| SRAM page-table pool | 48 × 2 KB = 96 KB (`g_l2_sram`), 32 tables cover the 32 MB window | P | `TLB_SRAM_L2_TABLES` | limited by `L2_TABLES` |
| PSRAM | none (`PICO2_NO_PSRAM=1`); upstream: 512 K L2 / 512 K app area / 6×64 K lib windows / 1 M heap / swap | P | `os_config*.json` | disabled; upstream analysis (§5.2) |
| processes | 3 (`pico2`) / 5 (WeAct) admission cap; 16 descriptor slots; upstream dynamic | C | `kProcAdmitCap`, `s_procs[kMaxProcSlots]` | yes (§5.3) |
| guest tasks (mailbox) | 3 / 5 matching `max_procs`, at most 8 (1 KB mailbox) | C, X | `guest_bridge.h` | yes, with a mailbox in pool memory (§5.7) |
| address spaces | 16 (`TLB_MAX_SPACES`) | C | `tlb_smmu.h` | yes: software ASIDs (§5.3) |
| app terminals (PTYs) | 8 (`kMaxAppTtys`) | C | `main.cpp`, `mux.py` | yes: the channel is a byte (§5.3) |
| threads per process | ARM root: 3 on `pico2` / 4 on WeAct (`2 + uos_threads_per_proc`, 1 / 2); RISC-V root: 2 | A | `proc_slot_t` | yes (§5.4) |
| thread binds in the TLB | `max_proc_slots × (2 + uos_threads_per_proc)` (48 / 64) | C | ports | yes (§5.4) |
| libraries per app / files looked at | 16 / dynamic (`kMaxLibs`, `LIB_HDR_MAX`) | A | `main.cpp` | yes (§5.4) |
| unwind tables per process (RISC-V) | dynamic list from the process heap (was 18) | A | `proc_slot_t::eh` | yes (§5.4, implemented) |
| heap regions a heap may grow by | 7 (`kHeapGrowRegions`) | A | `xheap[]` | yes (§5.4) |
| `atexit` entries | dynamic list from the process heap (was 16) | A | `app_atexit_push` | yes (§5.4, implemented) |
| VMAs per space | up to 85 in one 2 KB table (`TLB_MAX_VMAS` = entries in a table) | A | `tlb_space_t` | on demand from the 48-table pool (§5.5) |
| L1 table per space | 256 entries, 1.5 KB payload in a 2 KB table, on demand | A | `tlb_space_t` | on demand (§5.5) |
| frames | shared arena: 56/48 `pico2`, 56/48 WeAct; floor 64 KB (16 frames); max `TLB_MAX_FRAMES` = 512 | C | `TLB_MAX_FRAMES` | borrowed from arena (§5.1) |
| swap bitmap | 32 KB SRAM fixed array for 1 GB max (`TLB_MAX_SWAP_SLOTS = 262144`); word count trims logically | P | `g_swap_bitmap` | fixed capacity; optional SD partition (§5.6) |
| SHM regions | 16 segments (`TLB_MAX_SHM`) in the 1 MB region at `0x61F00000` | C | `posix.h` | yes (§5.5) |
| fixed shared-VA library window | 4 MB at `0x61B00000`–`0x61EFFFFF` | P | `posix.h` | reserved; per-unit ranges allocated (§8) |
| pool / block tables | `kPoolBlocks` = 184 (`kMaxProcSlots × (4 + kHeapGrowRegions) + 8`) | C | `blk_t` arrays | yes (§5.1) |
| cache app entries | 48 (`kMaxCachedApps`) | C | `s_cdata_v` | yes (§5.2) |
| flash app store directory | 255 usable entries (two 16 KB copies: superblock + 64 B entries, last sector scratch) | C | store layout | could grow by chaining; low priority |
| main stack | `pico2` 8 KB / WeAct 12 KB default, `UNIX_APP_NEEDS`, cap 64 KB | S | loader | learned (§5.8) |
| heap | `pico2` 4 KB / WeAct 6 KB default; native grows (up to 7 regions), guest grows via RPC up to 4 regions | S | loader, `rv_rt.c`, `arm_rt.c` | learned + growing guests (§5.7, §5.8) |
| thread stack | `pico2` 2 KB / WeAct 3 KB default | S | loader | learned / separate pool block |
| input ring | 64 B per process | S | `rx_buf` | could be a pool block; low priority |
| `rv_sup` / `arm_sup` SRAM | 8 KB at `0x2007C000` (uses 6,140 B) / 20 KB at `0x2007A000` (20,212 B `pico2`, 20,216 B WeAct) | X | linked there | no: the guest core runs it at that address |
| mailbox, guest stack | `0x2007F000`, stack top `0x20080000` | X | `guest_bridge.h` | the base stays; its contents can point to pool memory |
| VRAM window | 32 MB per space (`0x60000000`–`0x61FFFFFF`); upstream 256 MB | X | the design of the soft MMU | no |
| SRAM, flash, 2 cores | 520 KB, 4 MB (`pico2`) / 16 MB (WeAct) | X | hardware | no |
| PSRAM | none on current profiles (upstream 8 MB) | X | hardware | no |

# 4. What cannot be dynamic, and why

- **Moving a block in use.** No translation for SRAM (or upstream PSRAM) (§2): a block
  given to a process stays where it is until freed. Everything below
  therefore *avoids* fragmentation (§5.9); nothing repairs it.
- **Process memory in VRAM.** 2 µs per access. VRAM stays what it is today:
  big data an app asks for (`mmap`, `malloc` ≥ 8 KB).
- **A stack that grows in place.** It is contiguous and below other memory;
  without an MMU it cannot be extended. It can be **sized right** (§5.8)
  and **checked** (ARM `PSPLIM`, RISC-V a PMP guard), not grown.
- **The guest supervisors' addresses.** Core 1 runs `rv_sup` / `arm_sup`
  linked at a fixed address; only what they manage can move.
- **Memory for the fault path, found in the fault path.** A page-in takes a
  frame inside the fault handler; it cannot wait for another user to give
  memory back (an eviction may write to the SD card: milliseconds).

# 5. The design

## 5.1 One SRAM manager

One allocator owns all SRAM between the image and the top reserve
(`0x20007000`–`0x2007C000`, 468 KB on ARM), set up in the port's first constructor, before the µOS++
free store:

- **Users**, each taking blocks from it: the OS heap (µOS++ default
  resource: a multi-region resource that asks for another region when
  full), the process blocks (today's pool), the TLB frames, the process
  table entries, the fixed stacks, the block tables.
- **Frames as the elastic user.** The TLB has a *floor* (e.g. 8 frames, so
  the VRAM machinery always works) and borrows everything else that is
  free, page by page. When another user needs memory, a **reclaimer
  thread** evicts frames (clean ones first: no I/O) and hands back whole
  runs. The fault path only ever takes frames the TLB already owns (§4).
- **Frames need not be contiguous.** `tlb_core` already addresses frames by
  index (`tlb_frame_ptr`: `base + (i << 12)`); the frame table becomes a
  list of 4 KB-aligned addresses instead (`TLB_MAX_FRAMES` becomes the table's capacity,
  grown with the manager).
- **Cost.** The reclaimer, a changed frame table, and a lock order (SRAM
  manager > TLB lock). The gain: an empty system lends ~300 KB to the VRAM
  cache; a full one gives it to the apps.

## 5.2 One PSRAM manager (upstream reference)

This section analyses the upstream 8 MB PSRAM board; the active `pico2` and
`weact-rp2350` profiles have no PSRAM (`PICO2_NO_PSRAM=1`) and instead use
the 24 KB SRAM cache-globals region, 48-table SRAM page-table pool, flash
app store and optional SD cold swap described in §2.2.

The same manager for upstream PSRAM (8 MB): L2 tables, app code, cached globals, library
windows, heaps that grow, and the swap tier.

- **Swap as the elastic user.** The PSRAM swap tier is a cache of the SD
  swap: its slots can be migrated to the card (one 4 KB write each) to give
  PSRAM back, as the frames do for SRAM. Its floor is what the PSRAM tier
  must keep to stay useful.
- **Library windows per process, not per slot.** Today slot *i* owns
  window *i* (64 KB) whether its app uses libraries or not; a window
  becomes a block sized from the libraries' `.data` + `.bss`.
- **L2 tables on demand** from the same manager (upstream: 512 KB kept in
  PSRAM; current no-PSRAM profiles keep 48 × 2 KB = 96 KB in SRAM).
- **The code-cache globals** (48 entries) become blocks, freed when an
  entry is dropped.

## 5.3 No fixed number of processes

- `s_procs[kMaxProcs]` becomes entries allocated from the SRAM manager
  (936 B each on `pico2` ARM / 960 B on WeAct ARM / 912 B on RISC-V today;
  it was 3,240 B before §5.5 moved the per-space L1/VMA tables out of the
  process entry), found by pid in a small table that grows.
- The other caps follow:
  - **address spaces** (`TLB_MAX_SPACES` 16): the ASID is a software tag
    (`uint16_t`); a space is a structure in the entry, so the cap becomes
    the tag's range, with a TLB flush when tags wrap;
  - **PTYs** (8): the `mux` channel is one byte; `kMaxAppTtys` and `mux.py`
    take more (e.g. 32) with a bitmap instead of a 32-bit mask;
  - **guest tasks**: §5.7.
- **Admission.** `exec` refuses only when memory is short, naming what is
  missing (as it does for the pool today).

## 5.4 No fixed per-process arrays

Threads, thread binds, libraries, unwind tables, heap regions, `atexit`
entries: each array in `proc_slot_t` becomes a small list taken from the
**process's own memory** (its block, or its heap), so it dies with the
process and costs nothing to an app that does not use it. The loader's
`kMaxLibs` stays one module-set size; the library file list is dynamic
(workspace/app area) for the time of the link.

*Implemented where no other side shares the size:*

- *`atexit` entries (16): a list whose nodes come from the process's heap,
  run last registered first (`app_atexit_push`, `elf_run_fini`). Self-test
  (2 checks): 40 handlers on a free slot with a 4 KB heap, all registered
  and run in reverse order, the list empty after.*
- *`memstat` app table (was a fixed 72 entries on the OS heap): now grows
  on demand from the OS heap (`memstat_ensure_l`), with no fixed app cap;
  this is in this `-share` copy.* *Since 30 December 2026 it grows in
  chunks of 8 entries (`memstat_add_l`), never copied: the doubled table
  (a new block next to the old one, for the copy) found no free piece big
  enough in the 32 KB OS heap on µOS++ 8.1 (12 bytes more per thread), and
  the heap's out-of-memory hook ended the system. That hook is now cleared
  at start: `new (std::nothrow)` returns null, the plain `new` still ends
  with `bad_alloc`. (`memstat_ensure_l` and its doubling: no longer used.)*
- *RISC-V unwind tables (was 18): a list from the process's heap; a module
  deregistering its table frees its node; the rest go at the process's end
  (the existing check: no ended process keeps one).*
- *The library files `exec` looks at (was 24, a 1,728 B static table): counted
  first, then listed dynamically in the workspace/app area below the module
  sets, with the table of store entries the exec pins (no fixed 24-file
  cap; the pins table goes back to a small one on every way out of the
  link).*

*Left as they are, because another side uses the same size: threads per
process and their binds (the guests' mailbox, sized from `guest_max_tasks`,
and the TLB port's table, sized by the build from `MAX_PROC_SLOTS`), libraries in one app's group
(`LIB_HDR_MAX` = `scl::reloc`'s `MAX_SET`, the guests' library header),
heap regions (the guest runtimes' `RT_HEAP_RGNS`), the command line
(`unix_args_t`, the app ABI). A process-table entry went from 964 to
872 B on `pico2` ARM (896 B on WeAct ARM where `uos_threads_per_proc = 2`;
916 to 848 B on RISC-V), the latest +132 B being the `.unix_share` process
reference array (`shares[LIB_HDR_MAX]`) in this `-share` copy.*

## 5.5 The TLB space on demand

- The **L1 table** (1.5 KB per space, always) is allocated on the first
  VRAM fault of the process: an app that never touches VRAM pays nothing.
- **VMAs** (32 × 24 B per space, always) become a list of blocks of 8.
- **SHM regions** (16) become a list.

*Implemented (L1 and VMAs): `tlb_space_t` keeps two pointers. Its L1
table (256 L2 pointers + their counts, 1.5 KB, `tlb_l1_t`) is one 2 KB
table of the shared page-table pool (on current no-PSRAM profiles the
48-table 96 KB SRAM pool `g_l2_sram`; upstream the PSRAM pool), taken at
the space's first page-table entry (under the TLB lock, like an L2 table:
no allocator call in the fault path). Its VMA table is another, taken at
its first mapping: up to 85 VMAs instead of 32 (`TLB_MAX_VMAS` = what fits
in one table), scanned only up to the highest one in use (`vma_hw`).
`tlb_space_destroy` gives all of them back (and any L2 table left without
a counted entry). A space costs 16 B of SRAM, not 2.3 KB: a process-table
entry is 936 B on `pico2` ARM / 960 B on WeAct ARM / 912 B on RISC-V
(descriptors come from the SRAM pool; the static `s_procs` is 64 B of
pointers; the `.unix_share` reference array is included), and the kernel's own
space in `tlb_g` shrank too. A page walk now reads its L1 entry from the
table pool (SRAM on the active profiles). Self-test (3 checks): a new
space holds no table; its first mapping takes the VMA table, its first
page the L1 table and an L2 table; destroyed, the 3 tables go back and its
frame is free. The SHM regions are global (`tlb_shm.c`), not per space:
left as they are.*

## 5.6 The swap bitmap

The upstream proposal was to size `g_swap_bitmap` from the partition found
at boot in PSRAM (it is touched once per swap-out, not per access).

*Current no-PSRAM implementation: the active profiles keep the fixed
32 KB `g_swap_bitmap` array in SRAM (`TLB_MAX_SWAP_SLOTS = 262,144`, 1 GB
at 4 KB per slot). `swap_bitmap_reserve` only trims the word count to the
found partition; storage remains 32 KB in `.bss`. There is no PSRAM fast
swap tier on `pico2`/WeAct: only the optional 1 GB microSD cold-swap
partition (Partition 2) is used, or none if Partition 2 is absent. The
upstream PSRAM build instead placed a boot-sized bitmap at the top of PSRAM
below its PSRAM swap tier.*

**Upstream history where the SRAM went (§5.5 + §5.6).** 32 KB (the
bitmap) + about 15 KB (6 entries and the kernel's space) on each root:
48 KB went to the arena (`sram_pool_kb_arm` 212 → 260,
`sram_pool_kb_riscv` 164 → 212). The upstream arena reached 388 KB on ARM
(97 frames) / 344 KB on RISC-V (86), pools up to 324 / 280 KB. The current
profiles are smaller (no PSRAM): `pico2` arena 224 KB ARM (56 frames) /
192 KB RV (48), pools 160/128 KB; WeAct arena 224/192 KB (56/48), pools
160/128 KB, with the 64 KB TLB floor and the 24 KB SRAM cache region.

## 5.7 Guests

- **Growing guest heaps.** A guest starts with the profile default heap
  (4 KB `pico2` / 6 KB WeAct; 8 KB upstream). `rv_sup` and `arm_sup` ask
  Core 0, through the mailbox, for another region when `malloc` finds no
  room; Core 0 takes it from the SRAM manager, then the upstream PSRAM
  manager if present, as for native apps (`xheap`). Point 3 of the open list.
- **A mailbox without a task cap.** The 1 KB mailbox keeps its address and
  holds a pointer to the task array, a pool block that grows with the
  processes (11 today at most).

## 5.8 Sizes the OS learns

- At exit, the OS records the app's **stack high-water mark** (stacks are
  filled with a pattern at `exec`; µOS++ already does it for its threads:
  `thread::stack::available ()`)
  and its **heap peak**, in the app's flash code-cache entry (rewritten
  only if the value changes by more than a step, to spare the flash).
- The next `exec` gives that, plus a margin, instead of the 16 KB / 8 KB
  defaults; `UNIX_APP_NEEDS` remains a minimum the app can insist on.
- A stack overflow (`PSPLIM` fault on ARM, PMP on RISC-V) ends the app with
  a message and raises the recorded size: the next run has more.
- This is "the OS finds out by itself" for memory, as it already does for
  PSRAM timing and flash.

## 5.9 Fragmentation, avoided

No compaction is possible (§4), so:

- **Long-lived from the top, short-lived from the bottom.** Process table
  entries, frames, L2 tables (long) from one end; app blocks and
  temporaries (short) from the other.
- **Size classes** for the many small blocks (entries, list blocks):
  no holes between them.
- **Overflow to PSRAM** on the upstream board, as its heaps could; the
  active no-PSRAM profiles have no PSRAM fallback and are bounded by the
  SRAM pool/arena.
- `free` shows the largest free block of each manager (it does for the pool).

# 6. What it costs

| Area | Cost |
|---|---|
| Speed | an allocation under one lock instead of a fixed address; negligible next to `exec`; frames: one indirection per page-in |
| Predictability | a fixed partition fails early and the same way each time; a dynamic one can fail later (an eviction storm, a fragmented pool). Floors (§5.1, §5.2) and admission (§5.3) keep it bounded |
| SMP | lock order: SRAM manager → PSRAM manager (upstream) → TLB; the reclaimer runs on either core; nothing allocates in an ISR |
| Boot | the SRAM manager comes first (port constructor); µOS++ gets a multi-region resource |
| Guests | the mailbox format changes (both supervisors, both bridges) |
| Tests | every manager needs fault injection: refuse the n-th allocation, sweep n (the `smart-tests` rule) |

# 7. In which order

Each step keeps both roots passing the `--all` self-test, adds its sweep
tests, and can be stopped after.

1. **Measure first.** Per-app stack high-water mark and heap peak, printed
   at exit (no behaviour change). Gives the numbers for 5.8 and the floors.
2. **Per-process arrays as lists** (§5.4) and **TLB space on demand**
   (§5.5): saves ~2 KB per process, removes 7 caps; local changes.
3. **Dynamic process table** (§5.3) with more PTYs and ASIDs.
4. **One SRAM manager** (§5.1): pool + OS heap first, then the frames as
   the elastic user with the reclaimer. The biggest step.
5. **One PSRAM manager** (§5.2, upstream only) and the swap bitmap from the card (§5.6; current profiles keep 32 KB SRAM).
6. **Guests**: growing heaps, the mailbox task array (§5.7).
7. **Learned sizes** (§5.8).

# 8. How it is tested

- **Fault injection in every manager:** a debug switch makes the *n*-th
  allocation fail; the self-test sweeps *n* over an `exec` (and a library
  link, a thread create, a page-in) and checks each case ends cleanly with
  nothing leaked (the managers' free totals as before).
- **Elastic users:** fill the pool with apps while a VMEM app pages; check
  frames are lent and given back, and that the floor holds.
- **Counts:** start processes until memory refuses (not a constant), on
  both roots, natively and as guests.
- **Learned sizes:** an app with a known stack depth; the second run gets
  the measured size; a forced overflow ends the app and raises it.

# 9. Decisions that are yours

1. **Scope.** All of §5, or a subset (e.g. steps 1–3 only, which keep the
   SRAM partition but remove the counts)?
2. **Frames as the elastic user** (§5.1): accept that a page-in may be
   slower when apps hold most of SRAM (fewer frames, more swap), in
   exchange for no fixed 128 KB?
3. **Floors**: minimum frames (current `frames_min_kb = 64`, 16 frames) and, upstream, minimum PSRAM swap tier?
4. **Learned sizes** written to flash (§5.8): allowed (a small flash write
   when an app's measured size changes), or kept in RAM only (lost at
   reboot)?
5. **Guest mailbox format change** (§5.7): acceptable to change both
   supervisors and bridges?
6. **Stack overflow checks** (`PSPLIM` / PMP guard): wanted as part of
   this, or later?

# 10. Big and small processes together

## 10.1 What a process takes today (measured)

On the active no-PSRAM streamed-cache path, a process's code is XIP in its
`FK_APP` flash extent, its globals and `lib_hdr_t` are in the 24 KB SRAM
cache-globals block, and its first heap and main stack are taken from the
SRAM pool (`proc_take_sram`, as separate blocks; the main stack is its own
`stack_blk`). A native app's heap then grows by separate regions (up to 7,
from the pool, then from the PSRAM heap on the upstream ARM root:
`heap_grow_take`); a guest's heap grows via `RV_RPC_HEAP_GROW` up to 4
regions from the pool. A second thread's stack is a separate pool block,
taken at `thread_create`. Code is always in flash. Upstream PSRAM put globals + first heap + main stack in the
pool and code in the PSRAM app area or flash.

The default seeded apps (`APPS=all`, 64 files), read from their files:

| | Value (current defaults) |
|---|---|
| globals | 4 to 60 B for small apps; kept in the 24 KB SRAM cache block when cached |
| `UNIX_APP_NEEDS` declared | none for most |
| so each takes from the pool | `pico2` 8 KB stack + 4 KB first heap (thread stack 2 KB); WeAct 12 KB stack + 6 KB heap (thread stack 3 KB); upstream 16 KB + 8 KB = about 24 KB |
| code (not in the pool on cached path) | 1.4 to 47 KB, XIP from the 1 MB `pico2` / 12 MB WeAct app store |

So the pool is filled by **defaults, not by need**: each `pico2` app
reserves about 12 KB of pool (upstream 24 KB) of which it most likely uses
a few KB (nobody measures it yet). The 160 KB ARM pool holds 13 such
12 KB defaults while the RISC-V 128 KB pool holds 10; `max_procs` now caps
at 3 (`pico2`) / 5 (WeAct), and upstream capped at 6.

## 10.2 Where a big app fails beside small ones

First fit, one block per process. For illustration with the WeAct ARM
160 KB pool and five 18 KB default-sized small apps (18 KB = 12 KB stack +
6 KB heap) started at 0, 18, ... 90 KB; the 1st, 3rd and 5th end (the
current slot cap is 5; upstream used 6 × 24 KB in a 260 KB pool):

```
pool 160 KB (WeAct ARM): [free 18][app2][free 18][app4][free 18][free 70]
```

124 KB are free, but the largest free block is 70 KB. A big app whose
block is 92 KB (e.g. 74 KB of `.bss` arrays + 6 KB first heap + 12 KB
stack) is refused, although the memory is there: **fragmentation**, which
cannot be repaired (no compaction, Section 4). A big *heap* is already
fine (it grows by regions); what fails is anything that must be one block.

## 10.3 What makes the mix work

Five changes, each small, in order of effect:

1. **Right-size the small ones.** Measure each app's stack high-water mark
   and heap peak at exit (stack filled with a pattern at `exec`), keep it
   (in RAM, or in its flash code-cache entry), and give the next run that
   plus a margin (§5.8). A small app goes from its 12–18 KB current default
   (24 KB upstream) to a few KB: several times more of them fit, and the
   space they leave is what a big app needs.
2. **Start heaps small, grow them.** The first heap region only a little
   above the measured peak (or 1 KB the first time), then regions as needed,
   as native heaps already do; the same for guests (a mailbox call,
   §5.7). The 7-region cap becomes a list (§5.4).
3. **No single block per process.** Stack, globals and first heap become
   separate blocks, each placed where it fits. Only the biggest of them
   must be contiguous, not their sum. In 10.2 the big app's 12 KB stack
   then fits an 18 KB hole, but its 74 KB globals + first heap still needs
   one 74 KB block, and the largest hole is 70 KB: that is what 4 and 5 are
   for.
4. **Place by size, so big holes stay big.** Small blocks (stacks, small
   heaps, below e.g. 8 KB) are taken from the top of the pool, packed
   best-fit; big ones from the bottom, first-fit. Small apps then crowd at
   one end, and their holes do not cut the big free space in the middle.
   (Size classes of 2 / 4 / 8 KB for stacks make the small end tidy.)
5. **Big pieces may go to PSRAM (upstream only).** On the upstream board
   a block bigger than the largest SRAM hole, or bigger than a threshold
   (e.g. 32 KB of `.bss`), could go to PSRAM (cached, directly addressable;
   slower on a cache miss), as heap regions already did. The active
   no-PSRAM profiles have no PSRAM tier: large blocks stay in SRAM, and
   with one SRAM manager (§5.1) the TLB frames give back SRAM when a big
   app needs it, down to the 64 KB floor.

With 1–4 the pool of 10.2 would hold the five small apps in maybe 30 KB
at its top (to be measured, step 1 of §7), and the big app's 74 KB at the
bottom, with room left; upstream with 5, a big app was refused only when
SRAM *and* PSRAM together had no room, while the current profiles are
limited to the 520 KB SRAM.

## 10.4 What it changes

| Area | Change |
|---|---|
| loader (`exec`) | three blocks instead of one; the sizes from the record kept for the app, else the defaults |
| exit | measure the stack (pattern) and the heap peak; keep them |
| `blk_alloc` | a placement by size (two ends); size classes for small blocks |
| heap | first region small; growth as a list; guests grow too (mailbox call) |
| big blocks | upstream: PSRAM fallback for globals and stacks (heaps have it); current no-PSRAM profiles have no PSRAM fallback |
| `free` | the largest free block at each end, the pool's use by small and big |
| tests | fill the pool with small apps in a sweep of orders, end some, start a big one: it must fit whenever the sum fits within one block's limit; fault injection on every block (`smart-tests`) |

## 10.5 Order for this goal

1. Measure (stack high-water mark, heap peak per app). *Implemented
   (base branch `micro-os-tlb-smmu-elf-opt-dyn`, and this `-share` copy
   with dynamic table growth): `memstat`, also printed at the
   end of the self-test. Each run is measured when it is reaped and kept
   per app as the most over its runs: the main stack and the second
   thread's (the µOS++ magic words left untouched), the native heap
   counted exactly (blocks with headers, all regions), a guest's stack and
   heap filled with the magic word by Core 0 before it starts and measured
   as how far they were touched. What an app is given does not change.*
2. Right-size from the measures; small first heap that grows (native).
   *Implemented (decided 18 December 2026: kept in RAM only, lost at
   reboot; stack margin +50 %, at least 1 KB). Learned only from runs that
   end with exit 0 and were not killed. Next run: stack = most used +
   50 % (at least + 1 KB), rounded to 256 B, above µOS++'s minimum for a
   native thread (256 B ARM, 2,048 B RISC-V: below it µOS++ takes the
   stack from its own heap); a native heap's first region = its peak,
   rounded, at most 8 KB (it grows past that); a guest's heap (fixed) =
   its peak with the stack's margin. `UNIX_APP_NEEDS` stays a minimum.
   A stack with no magic word left at its bottom (it may have overflowed:
   nothing traps it yet) prints a warning and doubles the next run's.
   Measured on the board before this step (`--all`): RISC-V root, 42 apps
   given 1,032,244 B of stack + first heap, used at most 71,660 B. Learned
   from every run that ended by itself: not killed or stopped, and not -1
   (a fatal error in the OS, `rv_sup` and `arm_sup` alike). A killed or
   stopped run counts too, with a bigger margin (what it used + at least
   2 KB, twice past 2 KB, before the +50%), so apps that are only ever
   killed (`case`, `smp`, `prod`, `cons`, `vmem`) learn as well; what is
   learned only grows. 2 self-test checks: `case` native and guest.*
3. Separate blocks; placement by size. *Implemented: the main stack is
   a pool block of its own (`stack_blk`) beside the globals + heap block,
   on every path (upstream PSRAM code-cache hit, streamed cache build or
   fallback load into the PSRAM app area; current no-PSRAM cached path has
   globals in the 24 KB SRAM cache region and heap + stack as two pool
   blocks). A block below 8 KB (`kSmallBlk`) is taken from the highest gap
   that fits, a bigger one first fit from the bottom; the bigger of the
   two pieces is taken first. The second thread's stack is placed the
   same way. The self-test checks it on the empty pool (3 checks): 12
   small blocks pack at the top and leave one free block from the bottom;
   every other one freed, that block is unchanged; a big block takes all
   of it.*
4. PSRAM fallback for big globals / stacks; guest heaps that grow.
   *PSRAM fallback implemented (upstream ARM root only): when the pool has
   no gap for a process's globals + heap block, it comes from the PSRAM
   heap area, as the heap's grown regions did. Stacks never went there.
   The active no-PSRAM profiles have no PSRAM heap area (`psram_heap_ok()`
   is false), so `proc_take_data` uses only the SRAM pool; the self-test
   checks the upstream path only when PSRAM is present.*

   *Guest heaps that grow, implemented: one more mailbox request,
   `RV_RPC_HEAP_GROW = 29` (a0 = bytes needed; rpc_out = the region,
   rpc_ret = its size), in both bridge headers; no field added or moved.
   When `malloc` in `rv_sup` / `arm_sup` finds no room in the first region
   or the grown ones, it asks Core 0, up to 4 regions per task. Core 0
   takes them as for a native heap (8 KB, then twice the previous one, at
   least what is needed; the SRAM pool, then the PSRAM heap area on the
   upstream ARM root) and keeps them in the process's list of grown regions, freed when
   the process ends. A guest's memstat heap counts its grown regions. The
   self-test's guest `oom` run checks that the heap grew (at least 2
   regions) and that the pool is as before once the app has ended (1 check
   per root).*
5. One SRAM manager with the frames as the reserve (§5.1), only if 1–4
   are not enough.

   *Implemented (first form of §5.1): the TLB frames (`frames_kb`) and
   the process pool (`sram_pool_kb`) are one SRAM arena, `s_sram`: on the
   current profiles 224 KB storage on ARM roots (56 frames; `pico2`/WeAct), 192 KB
   on `pico2` RISC-V (48 frames) and 192 KB on WeAct RISC-V (48 frames). Upstream it was
   388 KB ARM (97) / 344 KB RISC-V (86). The TLB uses every frame that no
   pool block covers. When the pool takes a block, `tlb_frames_lend` takes
   the frames under it out of the TLB (a frame shared by two blocks is
   counted twice: `lent` in its metadata); a frame holding a page has it
   evicted first, as the clock does (shot down on every core, written back
   if dirty to SD; upstream also PSRAM). A pinned frame, or the floor, makes
   the pool's allocation fail. `blk_free` / `blk_shrink` give back the
   frames no block covers any more. The TLB always keeps `frames_min_kb`
   (64 KB, 16 frames); the pool maximum is 160 KB ARM / 128 KB `pico2` RV
   (128 KB WeAct RV), and an idle system gives the VRAM cache all 56/48 or
   56/48 frames. No reclaimer thread is needed: the frames are taken back
   when the pool allocates, under the pool's lock, then the TLB's. `free`
   shows the TLB's frames now and the pool's maximum. Self-test (4 checks):
   an empty pool borrows nothing; a 64 KB block borrows its 16 frames and
   gives them back; the pool takes all but the floor, not a page more;
   pages in frames the pool takes are evicted and read back intact.*

   *Frame checks (added after one ARM run where `cons-arm.elf` read bad
   frames from one SHM ring page, not seen again since):
   (a) a frame is evicted (by the pool or the clock) only if its page
   still points back to it; otherwise the eviction is refused and
   counted (`stale_frames`). (b) `tlb_frames_check` counts frames whose
   page does not point back, or that are both used and lent.
   (c) `TLB_POISON_FREE` (on): a frame that becomes free is filled with a
   pattern, its first two words saying how (page released: ASID and vpn;
   pool return: the block's first frame, its size, the pid freeing it);
   a 1-bit-per-frame bitmap marks the filled ones. When such a frame is
   taken again (a page or the pool) a changed word is counted
   (`poison_bad`) with the frame, the offset and that tag. `free` shows
   one line, `Frame chk`; the self-test checks all three are 0 after the
   SHM test and at the end (2 checks). Cost: no RAM tables beyond the
   bitmap; a 4 KB fill and scan per freed frame.*

Steps 1–3 are local to `main.cpp` and need no change to `tlb_smmu`, the
guests or the linker scripts.
