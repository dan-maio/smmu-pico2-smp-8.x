# Runtime, memory, flash store and guest reference (no-PSRAM profiles)

Verified against current `tests/rp2350-unix-lite/main.cpp`,
`os_config*.json`, `tlb_smmu`, `README-PICO2.md`, `docs/libraries.md`,
`docs/new_app.md`, `docs/psram_flash_apps_design.md` and
`docs/dynamic_design.md` annotations. Re-check source after changes.

## 1. Hardware and software MMU

- Target boards: RP2350A Pico 2 (4 MB flash) and WeAct RP2350B (16 MB
  flash); both 520 KB SRAM, **no PSRAM**, 2 cores (Cortex-M33 or Hazard3
  per root/guest), no hardware MMU.
- `libtlb_smmu` traps VRAM `0x60000000`–`0x61FFFFFF` (32 MB window) via ARM
  MPU / RISC-V PMP No-Access and emulates loads/stores/atomics/FPU ops in
  the fault handler. Soft TLB: 32 entries, 2-way, `(ASID, VPN)` tagged.
- Page tables: per-space 1 KB L1 directory + on-demand L2/VMA tables from a
  **48-table × 2 KB = 96 KB SRAM pool** (`g_l2_sram`; 32 tables for the
  32 MB window plus per-space L1/VMA tables). No PSRAM tables/pool.
- VRAM access ~2 µs hit; **code never runs from VRAM**; code runs from
  flash XIP only. SRAM blocks cannot move/compact.
- Shared memory is the top 1 MB of VRAM: `0x61F00000`–`0x61FFFFFF`,
  ASID 0, up to 16 named segments, names <24 chars, trailing guard page;
  `shm` output/tests use `0x61f00000`.
- Fixed shared-library data window: 4 MB `0x61B00000`–`0x61EFFFFF`
  (`TLB_LIB_FIXED_BASE/SIZE/END`); page 0 `0x61B00000` is per-process
  `__unix_sys`, data allocations start `0x61B01000`; only `TLB_MAP_LIB`
  mappings may map there; auto `mmap` skips it.

## 2. Memory map (default profiles, 64-file seed)

### SRAM (`0x20000000`, 520 KB)

- Linker `RAM` ends: ARM `0x2007C000` (496 KB); RISC-V `0x2007A000`
  (488 KB). Final 8 KB of 520 KB (`0x20080000`–`0x20081FFF`) unused by map.
  - ARM roots: `rv_sup.bin` 6,140 B in 8 KB slot at `0x2007C000` (entry
    `0x2007C200`), `rv_sup_xip.bin` 38,320 B at `0x102F0000` (64 KB slot),
    mailbox 1 KB `0x2007F000`, stack top `0x20080000`.
  - RISC-V roots: `arm_sup.bin` ~20 KB (20,224 B pico2 / 20,228 B WeAct) in
    20 KB slot `0x2007A000`; mailbox `0x2007F000`; stack top `0x20080000`.
- `pico2` ARM: µOS++ heap 32 KB + boot stack 8 KB in linker script;
  `__StackTop` `0x20078008`, spare 16,376 B to `0x2007C000`.
  `weact-rp2350` ARM: `__StackTop` `0x200780a8`, spare 16,216 B.
- `pico2` RISC-V: µOS++ heap 49,584 B (`0x2006de50`–`0x2007A000`; link
  requires ≥48 KB). WeAct RISC-V heap 49,456 B
  (`0x2006ded0`–`0x2007A000`).
- **Shared SRAM arena** `s_sram`: `(frames_kb + pool_kb) × 1024` storage
  (pico2 224/192 KB, WeAct 224/192 KB):
  - `pico2`: 224 KB ARM / 192 KB RV (56 / 48 × 4 KB frames when the pool is empty).
  - `weact-rp2350`: 224 KB ARM / 192 KB RV (56 / 48 frames).
  - TLB floor `frames_min_kb` = 64 KB (16 frames); configured pool 160/128 KB  `pico2`,
    160/128 KB WeAct. Pool blocks lend/evict frames under blocks down to
    floor; block free returns frames. Frame consistency/poison checks in
    `free`.
- **Static SRAM MMU/cache state:** 48 page tables = 96 KB, 32 KB swap
  bitmap, 24 KB SRAM cache-globals region. Process descriptors are not
  static: each (~0.9 KB) comes from the SRAM pool at exec (at most
  `max_procs` 3 `pico2` / 5 WeAct; bound `MAX_PROC_SLOTS` 16).
- **Process memory:**
  - Active streamed flash cache: app + ordinary library code in `FK_APP`
    flash extent; initial globals/lib_hdr in 24 KB SRAM cache-globals
    region; heap + main stack in SRAM pool block.
  - Second-thread stack: separate pool block at `sys_thread_create`, freed
    at join (default 2 KB `pico2` / 3 KB WeAct).
  - Small (<8 KB) blocks allocate from top of pool, big blocks first-fit
    from bottom; native ARM heaps grow from SRAM pool up to 7 extra
    regions (min 8 KB doubling); guest heaps grow via `RV_RPC_HEAP_GROW`
    up to 4 regions; no PSRAM heap.
- **`memstat` / learned sizes:** RAM-only measurements of main/second
  stack and heap; next runs get learned sizes (stacks peak +50% min +1 KB,
  rounded 256 B; heaps sized to peak+margin; killed runs larger margin);
  `UNIX_APP_NEEDS` remains a minimum. Lost at boot (not persisted).
- **TLB/swap:** per-space L1/VMA tables from SRAM table pool on demand;
  swap bitmap 32 KB covers 1 GiB (262,144 slots; 1,024 MiB partition yields
  262,080 usable slots; last 256 KB reserved). Optional raw SD Partition 2
  is the only swap tier; without it only arena resident frames exist.

### PSRAM: none

Both profiles compile out PSRAM bring-up/app area/library windows/heap/fast
swap tier (`PICO2_NO_PSRAM=1`). PSRAM keys in JSON are validation-only.
Upstream PSRAM layout in old design docs is reference only.

### Flash

- `pico2`: 4 MB at `0x10000000`–`0x103FFFFF`. Kernel image + 64 seeds ends
  ARM `0x100fd9d0`, RISC-V `0x101106b8`; `rv_sup_xip` slot
  `0x102F0000`–`0x10300000`; app store 1 MB `0x10300000`–`0x103FFFFF`.
- `weact-rp2350`: 16 MB `0x10000000`–`0x10FFFFFF`; kernel ends ARM
  `0x100fe4d0`, RISC-V `0x10111228`; same `rv_sup_xip` slot; app store
  12 MB `0x10400000`–`0x10FFFFFF`.
- App store layout: two 16 KB directory copies (253 usable entries × 64 B
  + superblock, per-sector CRC32), 4 KB extents, last 4 KB sector scratch.
  Entry kinds `FK_APP` (streamed app + ordinary libraries + globals
  template), `FK_LIBSHARE` (global fixed-VA `.unix_share` unit),
  `FK_LIBFILE` (raw `.lib` copy), `FK_DATA` (WeAct only). `FK_LIBUNIT`
  per-slot units are upstream PSRAM reference only; no-PSRAM ordinary
  libraries are in the app extent.
- Cache key: file name/hash, ISA, size/CRC32, OS build ID (exports,
  supervisors, `rv_sup_xip`), and shared-unit extents/generations; frame
  has globals block offset (`data_blk`, SRAM cache block offset biased by 1
  on no-PSRAM). Max 48 cached app entries; a running copy is never
  shared: a second instance gets its own entry (there is no RAM loader). Eviction order when full: cached
  apps, library-file copies, units (not in use). Stale/unreadable directory
  entries dropped at boot.
- `flash_data_files`: enabled `weact-rp2350` (`flash put`, `sys_flash_map`,
  `sys_flash_mmap`, `sys_flash_mmap_rw`), disabled `pico2` (returns NULL /
  refuses `flash put`).
- **Flash writer:** `flash_rp2350.cpp` runs from SRAM `.data.ramfunc`;
  cleans XIP cache, saves/restores QMI flash settings, parks Core 1 per
  XIP-off sector (native/guest park handshake; timeout ~500 ms abandons
  transaction like power cut), erases 4 KB/programs 256 B; one sector op
  measured up to ~81 ms; UART can lose typed input during erase.
- `flash` commands: `flash`/`ls`, `rm NAME`, `clear`, `put FILE [NAME]`
  (WeAct), `test`, `check`, `pctest`/`evtest` diagnostics, `stress`.

### VRAM (`0x60000000`–`0x61FFFFFF`, 32 MB)

- 27 MB private/general `0x60000000`–`0x61AFFFFF` + 4 MB fixed shared-VA
  `0x61B00000`–`0x61EFFFFF` + 1 MB SHM `0x61F00000`–`0x61FFFFFF`.
- Apps use `mmap`/`munmap`/`mprotect`/`sys_vmalloc`/`sys_vfree`;
  `sys_vread`/`sys_vwrite` for block copies; kernel `.vram_bss` scratch
  1 MB; `vtest` checks 1 MiB `new[]`/`delete[]` + 1 MiB `.vram_bss`.
- Flash data files on WeAct can map via `sys_flash_map` (XIP pointer),
  `sys_flash_mmap` (read-only VRAM view, clean pages dropped), and
  `sys_flash_mmap_rw` (CoW writable view, dirty pages swap).

## 3. Dynamic features status

- **Implemented:** shared SRAM arena frame lending/floor/eviction/poison
  checks; dynamic `atexit` and RISC-V unwind lists; dynamic library file
  list/pins; TLB L1/VMA tables on demand; swap bitmap 32 KB; `memstat`
  learned stack/heap (RAM only); guest heap growth via `RV_RPC_HEAP_GROW`;
  streamed flash cache (patch 0007), SRAM cache-globals region, fixed-VA
  `.unix_share` `FK_LIBSHARE`, cached `.lib` `FK_LIBFILE`, WeAct data files.
- **Not implemented / reference analysis:** unified OS/PSRAM managers,
  persistent learned sizes, stack-overflow trap,
  elastic swap, etc. Check `docs/dynamic_design.md` §5/§10.5 annotations.

## 4. Loader, libraries, C++ runtime

- `scl::reloc` patches 0001–0007; apps/libraries `ET_REL` (`-r`,
  `apps/app_elf.ld`, `--force-group-allocation`; RISC-V EH uses
  `app_elf_eh.ld` + crtbegin/crtend). The OS uses patch 0007
  `measure_split_set_no_init` / `load_split_set_stream_no_init` (stream
  code/exidx/exports to ascending run-address sink into flash extent;
  writable data goes to RAM globals block); `MAX_SECTIONS=64`, `MAX_SET=16`
  (app + ≤15 libs). Loader serialized, freestanding, non-PIC only.
- Resolution order: `__unix_sys` -> OS/supervisor exports -> shared unit
  export tables in flash (`FK_LIBSHARE`) -> linked group (per-app libs,
  app last). Root library files listed dynamically (no fixed 24-file cap);
  cycles grouped into one unit; app-importing libs per-app.
- No-PSRAM library behavior: raw `.lib` cached as `FK_LIBFILE`; ordinary
  libraries link with app into `FK_APP` extent; `.unix_share` self-contained
  units become global `FK_LIBSHARE` (code XIP + data template, mapped CoW
  at fixed VA, `__unix_sys` at `0x61B00000`).
- C++ runtime in OS/supervisors: full libsupc++ + ARM EHABI unwinder (ARM
  root/`arm_sup`), full libsupc++ + libgcc DWARF unwinder (RISC-V root,
  `rv_sup` XIP at `0x102F0000`); per-thread/task exception state/heap;
  `DL_EXIDX_MAX = max(16, 4*max_proc_slots)` (64 on both); RISC-V
  unwind lists per process/task dropped at exit; RISC-V EH modules use
  `app_elf_eh.ld` + crtbegin/crtend.
- Guest supervisors: raw fixed SRAM binaries; mailbox task slot 116 B,
  max 8 tasks; native threads unpinned; guest cooperative single-task,
  `sys_thread_create` returns -1; syscalls/VRAM traps via mailbox RPC to
  Core 0 `guest-proxy`; guest supervisor runs guest constructors/destructors
  and passes `lib_hdr_t`/unwind info from task slot.

## 5. Shell commands and diagnostics

`help`: `uname`, `arch`, `ls`, `cat <f>`, `write <f> <txt>`,
`rm <f|*.LOG>`, `echo <txt>`, `rx <f> <sz>`, `tx <f>`, `free`, `ps`,
`shm [rm <n>|clear]`, `exec [-u] [-l lib]... <bin>` (`-u`: user mode, native apps; `-l`: that library file first, flash copy keyed on the list), `spawn <b1> [b2..]`,
`kill <pid|name|all> [...]`, `wait`, `mux [on|off]`, `vtest`, `sdbench`,
`exit`, `flash [ls|test|check|put <f> [name]|rm <name>|clear|evtest|pctest]`,
`bench <app> [runs]`, `lib [ls|rm <name.lib>]`, `memstat`.

- `free`: TLB frames/pool (shared arena), VRAM window/table use, flash
  size/kernel/app store, Cache Data (24 KB SRAM), SD swap, TLB stats,
  frame checks. OMITS PSRAM Heap/App Area/Tiered Swap rows when no PSRAM.
- `flash ls`: cached app/file/unit entries and store free space;
  `flash put` WeAct only; `flash rm`/`clear`; `flash check` CRC checks.
- `lib ls`/`lib rm NAME.lib`: card library files + cached `FK_LIBFILE` +
  `FK_LIBSHARE` entries + cached apps; refuses in-use units; card file
  stays.
- `memstat`: per-app measured stack/heap and next-run learned sizes.
- `vtest`: 1 MiB `new[]`/`delete[]` + 1 MiB `.vram_bss`; `sdbench`: 256 KB
  SD write/read + word verify; `mux.py --test` drives windows/SHM/keyboard/
  kill and dynamic free-frame check.

## 6. Test suites and expected results

- **Host-Linux gate:** `make -C tests/rp2350-unix-mixt/host test` — builds
  apps/fixtures/test apps as Linux binaries/shared objects using
  `host/unix_host.h`; finite apps incl. `huge`, signal apps, SHM pairs,
  `shm_cpp` loop/timeout/'x', solvers (1000×1000 C/C++), library fixtures/
  tests. Current gate: **44 passed, 0 failed**.
- **Board validation (WeAct RP2350B):** all four images boot; `mux.py
  --test` **19/19**, `test-shell.py` **48/48** for `weact-arm`,
  `weact-riscv`, `pico2-arm`, `pico2-riscv` with default 64 seeds. `test-shell.py` checks frames `N/N` (56/56
  ARM, 48/48 pico2 RV, 48/48 WeAct RV idle), SHM `0x61f00000`, `shm_cpp`,
  `shx` + 14 shared-library test apps, concurrent `cb`+`shx`, `vtest`,
  line editing; `--mat` adds 3 long solvers; optional
  `huge` adds 2 checks when ELFs on card.
- Optional `huge` fixture: `tests/rp2350-unix-mixt/huge/` (8,000 functions
  + 32,768-word table; loaded ~306,944 B ARM / ~363,614 B RV; files
  587,388 B / 687,192 B); not default seeded; copy both ELFs to FAT32 root
  with card reader or seed with `--app` (changes image ends); `--push`
  cannot transfer them (>128 KB on both boards).
- Standalone app/library Makefiles (`calc/oper/tpc/tpc-split/cppdemo/cppeh/
  uosapi/fmap/big/libs/huge`) produce ignored `*.elf`/`*.lib`/
  `*.full`/`loc-*.txt` in their folders.

## 7. Quick memory budget facts

| Resource | Value |
|---|---|
| `pico2` arena / pool / frames idle | arena 224 KB ARM (56), 192 KB RV (48); pools 160/128 KB; floor 64 KB (16) |
| WeAct arena / pool / frames idle | arena 224 KB ARM (56), 192 KB RV (48); pools 160/128 KB; floor 64 KB (16) |
| Page tables | 48 × 2 KB = 96 KB SRAM (32 window + L1/VMA) |
| Processes / guest tasks | 3/3 pico2; 5/5 WeAct |
| Default needs | 8/4/2 KB pico2; 12/6/3 KB WeAct; `uos_threads_per_proc` 1/2 |
| Cache-globals region | 24 KB SRAM (both) |
| VRAM | 32 MB: 27 MB general + 4 MB fixed shared-VA + 1 MB SHM |
| Flash app store | pico2 1 MB `0x10300000` (data off); WeAct 12 MB `0x10400000` (data on) |
| Seed set / limits | 64 files; app ≤ app-store size (1 MB/12 MB); `.lib` ≤1 MB; push ≤128 KB |
| Image ends | pico2 `0x100fd9d0`/`0x101106b8`; WeAct `0x100fe4d0`/`0x10111228` |
| Supervisors | `rv_sup` 6,140 B @`0x2007C000`, `rv_sup_xip` 38,320 B @`0x102F0000`; `arm_sup` ~20 KB @`0x2007A000` |
