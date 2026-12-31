---
name: "UnixMixt Dyn Development (No-PSRAM Pico 2 / WeAct, Streamed Relocation)"
description: "Work safely in RP2350-UnixMixt dyn for the no-PSRAM pico2 and weact-rp2350 profiles: two ARM/RISC-V roots, streamed flash app cache and data files, 48-table SRAM page tables, shared SRAM arena, SCL reloc loader, guest supervisors, os_config*.json, CMake presets, host portability gate, docs/figures/address bookkeeping and board tests. Use for OS/kernel/loader/memory/flash/supervisor/build/script/doc changes in this repository."
---

> **Pico 2 / WeAct port note:** Active profiles are no-PSRAM `pico2`
> (4 MB flash, 1 MB app store, data files off) and `weact-rp2350`
> (16 MB flash, 12 MB app store, data files on). Both enable the streamed
> flash app cache and `.lib` cache. Authoritative values/commands are in
> `.opencode/skills/pico2-unixmixt-dev/SKILL.md`, `README-PICO2.md` and
> `docs/code_organization_and_build.md`. Upstream PSRAM text below is marked
> reference only; never apply PSRAM/upstream counts to these profiles.

# UnixMixt Dyn Development

Repository: `/home/dan/Downloads/PICO2/mmu-pico2`
(branch `code-in-flash`). For apps/libraries also load
`unixmixt-portable-app`; for docs/counts/PDFs/tests load
`unixmixt-docs-and-tests`.

## 1. Read before editing

| Need | Read |
|---|---|
| Current port overview, profiles, memory/flash/SD, build/flash/test, validation | `README-PICO2.md` |
| Full README: build, options, `os_config*.json`, shell, tests, images/counts | `README.md` |
| Source map, CMake/profile pipeline, generated files, `.opencode` catalog | `docs/code_organization_and_build.md` |
| Apps, host portability, needs, flash cache, data files, C++/EH, UOSAPI | `docs/new_app.md` |
| Libraries, symbols, units/store, no-PSRAM layout, fixtures | `docs/libraries.md` |
| `scl::reloc`, C++ runtime, native/guest cases | `docs/cpp_apps_design.md`, `docs/elf_combinations.md` |
| Flash writer/cache/store; active no-PSRAM layouts + upstream PSRAM reference | `docs/psram_flash_apps_design.md` |
| Dynamic memory/count analysis (imported reference) | `docs/dynamic_design.md` (top note + §10.5) |
| Shared-code/PIC feasibility; fixed-VA window | `PIC.md` |
| Full OS shell, SMMU, guest switch, OpenOCD, app-writing handbook | `docs/TLB-SMMU-MIXT.md` |
| Overview/memory/performance/counts/examples | `docs/ABSTRACT.md`, `docs/ABSTRACT_explained.md`, `example.md`, `execution_steps.md` |
| Host Linux gate | `tests/rp2350-unix-mixt/host/README.md`, `host/unix_host.h` |

Detailed references in this skill:
- `../pico2-unixmixt-dev/references/configuration-and-build-reference.md` —
  authoritative target keys/values/validation, presets, outputs, seed list,
  shell options.
- `references/configuration-and-build-reference.md` and
  `references/runtime-memory-storage-reference.md` — imported upstream
  references; cross-check with the pico2 reference/selected JSON before use.

**Current code/config is authoritative.** Design docs keep historical
sections; use their *as implemented* / *Implemented* notes.

## 2. Hard facts

### Roots, presets, profiles, tools

| Preset | Root | Profile | Build dir | Image |
|---|---|---|---|---|
| `arm` | 2× Cortex-M33; Core 1 guest Hazard3 (`rv_sup`) | `pico2` | `build/arm` | `rp2350-unix-lite.elf` |
| `riscv` | 2× Hazard3; Core 1 guest Cortex-M33 (`arm_sup`) | `pico2` | `build/riscv` | `rp2350-unix-mixt-rv.elf` |
| `weact-arm` | same ARM root | `weact-rp2350` | `build/weact-arm` | `rp2350-unix-lite.elf` |
| `weact-riscv` | same RISC-V root | `weact-rp2350` | `build/weact-riscv` | `rp2350-unix-mixt-rv.elf` |

- `os_config.json` is `pico2`; `os_config-weact-rp2350.json` is WeAct.
  `cmake/os-config.cmake` validates the selected JSON and writes
  `build/<preset>/gen/os_config.h` + `CFG_*`. Never hard-code sizes in
  `main.cpp`; edit JSON and use generated defines/`CFG_*`.
- Pinned xPacks (`package.json`): ARM GCC 15.2.1-1.1.1, RISC-V GCC
  15.2.0-1.1, OpenOCD 0.12.0-7.1. CMake rejects non-xPack compilers.
- `scripts/clone-deps.sh` (run by the CMake configure: at each build)
  clones the µOS++ 8.1 packages (`smp-development-8.1`) and applies their
  patches on `tlb-smmu-local`: kernel 3, RISC-V port 2, Cortex-M
  port 1 (`patches/*/merged/`: history, in µOS++ now).
  SCL-shared-new and `common-elf-reader` hold their former patches (7 and
  1; 0007 = streamed split-set): history, not applied.
- Hardware: WeAct RP2350B (16 MB flash, tested) and standard Pi Pico 2
  profile (RP2350A, 4 MB flash, exercised on same WeAct wiring and tested
  on a standard Pico 2 board). Both no PSRAM, 520 KB SRAM,
  microSD SPI0 GPIO16–19 @12 MHz, UART0 GPIO0/1, LED GPIO25.
- CMake option `BOARD_PROFILE` (`pico2`/`weact-rp2350`); `PICO2_NO_PSRAM=ON`
  on both; `SD_PIO_SDIO=ON` rejected.

### Memory and storage (current defaults)

- **pico2:** 4 MB flash; app store **1 MB at `0x10300000`**,
  `flash_data_files=0`,
  `flash_cache_globals_kb=24`; 3 processes / 3 guest tasks; defaults
  8 KB stack / 4 KB heap / 2 KB thread stack; `uos_threads_per_proc=1`;
  configured pools 160 KB ARM / 128 KB RISC-V ; arena 224 KB ARM / 192 KB RV
  (56/48 × 4 KB frames idle), TLB floor 64 KB (16 frames); 48 page tables
  = 96 KB; 32 MB VRAM window; fixed shared-VA data window 4 MB
  `0x61B00000`–`0x61EFFFFF`; SHM at `0x61F00000` (1 MB); image ends ARM
  `0x100fd9d0`, RV `0x101106b8`; ARM spare 16,376 B; RV heap 49,584 B
  (link assert ≥48 KB).
- **weact-rp2350:** 16 MB flash; app store **12 MB at `0x10400000`**,
  `flash_data_files=1`,
  `flash_cache_globals_kb=24`; 5 processes / 5 guest tasks; defaults
  12/6/3 KB; `uos_threads_per_proc=2`; configured pools 160 KB ARM / 128 KB RISC-V ;
  arena 224 KB ARM / 192 KB RV (56/48 frames); same 48 tables/32 MB window;
  image ends ARM `0x100fe4d0`, RV `0x10111228`; ARM spare 16,216 B; RV heap
  49,456 B.
- **No hardware MMU:** `libtlb_smmu` traps the 32 MB window
  `0x60000000`–`0x61FFFFFF` via MPU (ARM)/PMP (RISC-V) and emulates
  accesses (~2 µs hit); code never runs from VRAM. 27 MB
  private/general + 4 MB fixed shared-lib + 1 MB SHM. 48 SRAM 2 KB page
  tables (96 KB; 32 for the window plus L1/VMA tables).
- **Shared SRAM arena:** `(frames_kb + sram_pool_kb_root) × 1024`; TLB
  keeps floor `frames_min_kb` 64 KB and lends the rest to the pool; cached
  apps use a pool block for heap + stack; code is only in flash. No PSRAM heap/app area; PSRAM keys
  in JSON are validation-only and unused (`PICO2_NO_PSRAM=1`).
- **Guest supervisors/mailbox:** `rv_sup.bin` 6,140 B at `0x2007C000` +
  `rv_sup_xip.bin` 38,320 B at `0x102F0000` (ARM roots); `arm_sup.bin`
  ~20 KB (20,212 B `pico2` / 20,216 B WeAct) at `0x2007A000` (20 KB slot);
  mailbox `0x2007F000` (1 KB), stack top `0x20080000`, ARM RAM ends
  `0x2007C000`, RISC-V RAM ends `0x2007A000`.
- **Code only in flash:** no RAM loader, no code paging, no overlays; big
  data goes to VMEM; `.lib` files stay on the SD card until `exec` needs
  them (`docs/big_code_and_data.md`, test `tests/rp2350-unix-mixt/bigcpp/`).
- **Streamed flash app cache (both profiles):** SCL patch 0007 streams
  app/ordinary-library code and exports into a flash extent (`FK_APP`),
  globals into a block of the 24 KB SRAM cache-globals region, code runs
  XIP; `.unix_share` libraries are global `FK_LIBSHARE` units (fixed-VA
  `0x61B00000`–`0x61EFFFFF`, `__unix_sys` page at `0x61B00000`,
  allocations from `0x61B01000`), raw `.lib` files cache as `FK_LIBFILE`.
  Without the store `exec` refuses the app. Cached app globals in 24 KB region, heap + stack in pool.
- **App store/limits:** two 16 KB directory copies (253 usable entries,
  CRC superblocks), 4 KB extents, max 48 cached app entries; a running
  copy is never shared: a second instance gets its own entry (no RAM loader); data files
  `FK_DATA` enabled on WeAct only (`flash put`, `sys_flash_map/mmap/mmap_rw`
  return NULL on `pico2`). Flash writes run from SRAM
  (`flash_rp2350.cpp` `.data.ramfunc`), park Core 1 per XIP-off sector;
  erase up to ~81 ms measured and can lose typed UART bytes.
- **Dynamic features implemented:** shared SRAM arena frame lending/floor,
  dynamic `atexit` and RISC-V unwind lists, dynamic library-file list/pins,
  `memstat` learning (RAM-only), guest heap growth via RPC, TLB L1/VMA and
  swap bitmap allocation, dynamic process admission (descriptors from the
  SRAM pool, bound `MAX_PROC_SLOTS` 16). Not implemented: unified OS/PSRAM
  managers, persistent learned sizes, etc. See
  `docs/dynamic_design.md` §5/§10.5; do not assume design sections are code.

### Loader, guest, C++ runtime

- Apps/libraries are `ET_REL` loaded by patched SCL `scl::reloc`
  (`measure_split_set_no_init` / `load_split_set_stream_no_init`,
  streamed into the flash cache); kernel fixed XIP. `MAX_SECTIONS=64`, `MAX_SET=16`
  (app + ≤15 libraries). Handle both architectures as data work.
  `scl::static`/`xip-static` are not drop-in substitutes.
- Guest supervisors are raw binaries at fixed SRAM addresses; mailbox task
  slot 116 B, max 8 tasks (1 KB mailbox), `guest_max_tasks` 1..8.
  Keep `rv_bridge.h` and `guest_bridge.h` in sync (static asserts).
- Guests are cooperative single-task; `sys_thread_create()` returns -1;
  guest syscalls/VRAM traps are synchronous RPCs to Core 0 `guest-proxy`;
  guest heap grows via `RV_RPC_HEAP_GROW` (up to 4 extra regions); print
  progress and check `sys_should_stop()`.
- C++ runtime lives in OS/supervisors: full libsupc++ + ARM EHABI unwinder
  (ARM root/`arm_sup`), full libsupc++ + libgcc DWARF unwinder (RISC-V
  root/`rv_sup` XIP at `0x102F0000`); per-thread/task exception state/heap;
  no duplicate unwinder in apps/libs. RISC-V EH modules use
  `app_elf_eh.ld` + `crtbegin-rv.o`/`crtend-rv.o`.
- `shprintf` buffer is 256 B: print help lines one per call.

## 3. Change-specific rules

### Kernel/TLB/loader/flash changes

- Preserve both roots (`ROOT_RV`, `__riscv`, CMake processor guards); build
  all four presets.
- Respect lock order; never sleep/yield/hold TLB/loader/flash locks across
  XIP-off; `flash_park_core1()` waits for guest supervisor park; do not add
  flash reads during XIP-off.
- Do not hard-code profile sizes: use selected JSON/generated defines;
  keep `TLB_MAX_THREAD_BINDS = max_proc_slots (16) × (2 + uos_threads_per_proc) ≤64`,
  `DL_EXIDX_MAX = max(16,4×max_proc_slots)`, mailbox task cap ≤11, RISC-V heap
  link assert ≥48 KB, image/`rv_sup_xip` below app store.
- Preserve `lib_hdr_t`, `rv_task_slot_t`, append-only `unix_api_t`, and
  build-id/store key invariants. Flash writes only via store/flash APIs;
  entry written last; cache/global blocks respected.

### Apps/seed/library changes

- Source changes alter embedded seed arrays and can move image ends.
  Rebuild all four presets; update every current address/count doc/figure.
- Default `APPS=all` seeds **64 files**: 14 built-in apps (7 × 2 ISAs) +
  6 mat/smp_mat solvers + 2 `shm_cpp` apps + 16 shared-library test apps
  (`sa`, `sb`, `sh-cppsh`, `cb`, `shx`, `myl`, `pc`, `alt` × 2) + 26 `.lib`
  fixtures (13/ISA). `README.TXT` is separate. Optional `huge` fixture is
  **not** seeded: 8,000 functions + 32,768-word table; loaded ~306,944 B
  ARM / ~363,614 B RV; files 587,388 B / 687,192 B; build with
  `make -C tests/rp2350-unix-mixt/huge`; copy both ELFs to FAT32 root with
  card reader or seed with `--app` (changes image ends); `--push` cannot
  transfer them (>128 KB on both boards). `test-shell.py` runs both
  `huge` apps only when `huge-arm.elf` is present; host gate always runs
  host `huge`.
- Seeded app files are limited by the app store
  (`app_store_mb × 1 MiB`: 1 MB `pico2`, 12 MB WeAct; checked by
  `seed-apps.py --max`).
  `.lib` ≤1 MB. FAT names ≤63 chars, letters/digits/`-`/`_`, one dot, no
  duplicates/`README.TXT`. Push limit from selected JSON: 128 KB on both
  boards, and runtime free pool block may be smaller.
- Read `docs/new_app.md`/`docs/libraries.md` for ABI/examples; run host gate
  for app/library edits.

### Shell/help/tools

- Test `help` output through final commands and prompt/markers used by
  `mux.py --test`/`test-shell.py`.
- Host Python edits: `python3 -m py_compile <file>`.
- `shell.sh` options: `--board pico2|weact-rp2350` (default `pico2`),
  `--root arm|riscv`; `--test` with `--root` implies `--all`;
  `--mux`/`--pty`/`--test` without root attach to running board; `--push`
  serial copy; `--app FILE` embeds in firmware; `--all`/`--apps` select
  seed set. Respect `--dev`/`DEV` serial exclusivity.

### Docs/figures/commit

- After build read `__flash_image_end`, `__StackTop`, heap symbols, seed
  counts, supervisor sizes; update all affected docs/figures/PDFs and grep
  old values across `README*`, `example.md`, `execution_steps.md`,
  `summary.md`, `PIC.md`, `docs/`, `.opencode/`, `docs/figures/`,
  `diagrams/`, `execution_steps_figures/`.
- Regenerate figures (`python3 docs/figures/make-figures.py`,
  `make-app-workflow*.py`, Graphviz `diagrams/*.dot`) and the tracked
  PDF of every Markdown file that changed (`sh docs/build-pdf.sh`); restore
  the other PDFs; do not run `git diff --check` on binaries.
- Commit/push on branch `code-in-flash` (remote `origin`) when the
  task changes this repo; preserve unrelated work; do not modify source repo
  `micro-os-tlb-smmu-code-reloc-dyn/`.

## 4. Build and test commands

```sh
# all four presets (required after firmware/app/library/config changes)
cmake --preset arm         && cmake --build --preset arm -j4
cmake --preset riscv       && cmake --build --preset riscv -j4
cmake --preset weact-arm   && cmake --build --preset weact-arm -j4
cmake --preset weact-riscv && cmake --build --preset weact-riscv -j4

# host-Linux portability gate (44 passed / 0 failed)
make -C tests/rp2350-unix-mixt/host test

# board tests (user runs hardware unless authorized; WeAct = default test board)
./shell.sh --board weact-rp2350 --root arm --test
./shell.sh --board weact-rp2350 --root riscv --test
./shell.sh --board pico2 --root arm --test
./shell.sh --board pico2 --root riscv --test
./shell.sh --board weact-rp2350 --root arm --mux
./shell.sh --test              # attach to running board
./shell.sh --push file.elf     # serial copy (≤128 KB)
./shell.sh --cmd "free"
```

Board serial: Raspberry Pi Debug Probe (CMSIS-DAP, 2e8a:000c); one program on port; `--mux` has split
screen panes with independent scrollback; focus pane before sending keys;
`--pty` uses Linux PTYs; close other serial readers. Validated on WeAct:
`mux.py --test` 19/19, `test-shell.py` 48/48 default on all four profile/root combinations.

## 5. Fast troubleshooting

| Symptom | Likely cause / fix |
|---|---|
| CMake: compiler not under `xpacks/.bin` | old build folder/missing xpm; `xpm install`, `cmake --fresh --preset ...` |
| `micro-os-plus-iii is missing` | run `scripts/clone-deps.sh` |
| kernel link: image runs into app store / RAM overflow / RISC-V heap <48 KB | reduce selected JSON pools/stacks/frames/apps; check `unix.ld`/`unix_rv.ld` asserts |
| `exec: cannot run '...' from flash: no SRAM pool block` | pool/cache-globals full or fragmented; `free`, `ps`, smaller `UNIX_APP_NEEDS`, big data to VRAM; kill apps |
| `cache: no extent` / `exec: cannot run '...' from flash: no extent` | no room for its code in the app store (1 MB/12 MB) |
| flash cache miss hangs/lost keys | flash erase up to ~81 ms; don't type during fill; park guest/Core 1 failure; check flash log |
| `lib rm` refused | unit/app in use by running process; kill first |
| guest `Core 1 did not leave scheduler` | native Core 1 thread held interrupts during long SD swap/syscall; check timeouts/locks |
| app stack overflow/corruption | raise `.stack`/`.thread_stack`; learned sizing helps after clean runs but never traps overflow automatically |
| `help` truncated | `shprintf` 256-byte buffer; split lines |
| RISC-V guest solver looks stalled | single-task cooperative guest + soft float + Core 0 RPC; check progress lines/`ps`; expected slower |
| `exec: cannot run 'app' from flash: ...` | app store off, full or not ready, or no SRAM for the lookup (reason after the colon); there is no RAM loader |
| Host test fails only on Linux | guard `unix.h`/`unix_abi.h`/`UNIX_APP_NEEDS`; include `host/unix_host.h` under `__linux__`; check POSIX semantics |
| image address/count mismatch docs | rebuild all presets, read actual map addresses and seed counts, sweep docs/figures/PDFs |
