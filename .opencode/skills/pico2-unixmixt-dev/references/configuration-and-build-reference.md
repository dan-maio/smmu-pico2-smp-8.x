# Configuration and build reference (verified against the tree)

This file records the concrete build/configuration facts of this repository.
If code/config changes, update both this file and the corresponding docs.

## 1. Tools and dependencies

- Tools are pinned in `package.json` and linked into `xpacks/.bin/` by
  `xpm install`:
  - `@xpack-dev-tools/arm-none-eabi-gcc` `15.2.1-1.1.1`
  - `@xpack-dev-tools/riscv-none-elf-gcc` `15.2.0-1.1`
  - `@xpack-dev-tools/openocd` `0.12.0-7.1`
  - `@xpack-dev-tools/cmake` `3.31.9-1.1`, `@xpack-dev-tools/ninja-build` `1.13.1-1.1`
- `CMakeLists.txt` requires `CMAKE_C_COMPILER` under the project's
  `xpacks/.bin/`; `shell.sh` runs `xpm install` if `xpacks/.bin` lacks a
  compiler/OpenOCD.
- Host requirements: CMake ≥ 3.25 for `CMakePresets.json` (top-level
  `cmake_minimum_required` is 3.20), Ninja, Python 3, Git, xpm.
- `scripts/clone-deps.sh` (run by the CMake configure, so at each build) clones under `build/xpacks/` at pinned commits and applies the patches below (µOS++ 8.1; history of mmu-pico2's `smp` setup: `patches.md`):
  - `@micro-os-plus/micro-os-plus-iii` (`smp-development-8.1`) + 9 patches in
    `patches/micro-os-plus-iii/` (local branch `tlb-smmu-local`)
  - `@micro-os-plus/micro-os-plus-iii-cortexm` (`smp-development-8.1`, + 1 patch, ARM root)
  - `@micro-os-plus/micro-os-plus-iii-devices-rp2xxx` (`smp`, no 8.1 branch, ARM root)
  - `@micro-os-plus/micro-os-plus-iii-riscv` (`smp-development-8.1`, + 2 patches, RISC-V root)
  - `@dan-maio/SCL-shared-new` (`master`) + its submodule
    `common-elf-reader`, at a commit that holds the 7 patches in
    `patches/SCL-shared-new/` (0007 adds the streamed split-set loader) and
    the 1 in `patches/elf32_read_parse-new/` (history, not applied).
  - Environment overrides: `UOS_GIT_BASE`, `UOS_KERNEL_BRANCH`,
    `UOS_CORTEXM_BRANCH`, `UOS_RISCV_BRANCH`, `UOS_RP2XXX_BRANCH`,
    `SCL_GIT_BASE`, `SCL_BRANCH`.

## 2. Presets / images / profiles

| Preset | Profile JSON | Toolchain | Build dir | Final ELF |
|---|---|---|---|---|
| `arm` | `os_config.json` (`pico2`) | ARM | `build/arm` | `rp2350-unix-lite.elf` |
| `riscv` | `os_config.json` (`pico2`) | RISC-V | `build/riscv` | `rp2350-unix-mixt-rv.elf` |
| `weact-arm` | `os_config-weact-rp2350.json` | ARM | `build/weact-arm` | `rp2350-unix-lite.elf` |
| `weact-riscv` | `os_config-weact-rp2350.json` | RISC-V | `build/weact-riscv` | `rp2350-unix-mixt-rv.elf` |

Common preset: Ninja, `xpacks/.bin` first in `PATH`,
`INTERACTIVE_SHELL=ON`. `BOARD_PROFILE` is `pico2` or `weact-rp2350`.
Board titles/descriptions: `Pico 2` / `standard Raspberry Pi Pico 2
(RP2350A)` or `WeAct RP2350B` / `WeAct RP2350B (RP2350B)`.

## 3. All `os_config*.json` keys and values

Both files share the schema checked by `cmake/os-config.cmake`; keys are
converted to uppercase defines in `<build>/gen/os_config.h` and decimal
`CFG_<KEY>` CMake variables.

| Section / key | `pico2` | `weact-rp2350` | Meaning / use |
|---|---:|---:|---|
| `board.uart_tx_pin` | `0` | `0` | UART0 TX GPIO (0..47) |
| `board.uart_rx_pin` | `1` | `1` | UART0 RX GPIO (0..47) |
| `board.led_pin` | `25` | `25` | Status LED GPIO (0..47) |
| `sram.frames_kb` | `64` | `64` | Nominal 4 KB frames in the SRAM arena (multiple of 4) |
| `sram.frames_min_kb` | `64` | `64` | TLB floor in the shared arena (multiple of 4, 32..frames_kb) |
| `sram.max_procs` | `3` | `5` | Optional cap on processes at once (0 = no cap; bound `MAX_PROC_SLOTS` 16) |
| `sram.default_stack_kb` | `8` | `12` | Default app main stack (1..64) |
| `sram.thread_stack_kb` | `2` | `3` | Default second-thread stack (1..64) |
| `sram.uos_threads_per_proc` | `1` | `2` | Extra µOS++ API threads allowed (ARM APIs) |
| `sram.default_heap_kb` | `4` | `6` | Default app heap |
| `sram.sram_pool_kb_arm` | `160` | `160` | ARM root SRAM process pool |
| `sram.sram_pool_kb_riscv` | `128` | `120` | RISC-V root SRAM process pool |
| `sram.l2_tables` | `48` | `48` | SRAM 2 KB page tables (48 × 2 KB = 96 KB; includes per-space L1/VMA) |
| `sram.vram_window_mb` | `32` | `32` | Virtual VRAM window (≤ `l2_tables`, 2..256) |
| `guest.guest_max_tasks` | `3` | `5` | Guest mailbox task slots (1..8) |
| `psram.app_area_base` | `"0x11080000"` | same | PSRAM app area key; validated, unused (`PICO2_NO_PSRAM=1`) |
| `psram.app_area_kb` | `512` | same | PSRAM app area size; unused |
| `psram.app_area_align` | `32` | same | alignment (power-of-two ≥8); unused |
| `psram.app_area_blocks` | `96` | same | blocks (≥2); unused |
| `psram.lib_window_base` | `"0x11100000"` | same | library window base; unused |
| `psram.lib_window_kb` | `64` | same | library window size; unused |
| `psram.lib_area_kb` | `512` | same | PSRAM library area; unused |
| `psram.psram_heap_kb` | `1024` | same | PSRAM heap area; unused |
| `flash.flash_base` | `"0x10000000"` | same | XIP flash base |
| `flash.flash_mb` | `4` | `16` | Flash size MB (linker `FLASH` length, OpenOCD/`free`) |
| `flash.app_store_base` | `"0x10300000"` | `"0x10400000"` | 4 KB aligned app store base inside flash |
| `flash.app_store_mb` | `1` | `12` | App store size: streamed app/unit extents + `.lib` cache (+ data files on WeAct) |
| `flash.flash_data_files` | `0` | `1` | Enable `flash put` / `sys_flash_map*` data files (WeAct) |
| `flash.flash_cache_globals_kb` | `24` | `24` | SRAM globals region for cached apps (multiple of 4 KB, ≥4 KB) |

### Derived values and validation (`cmake/os-config.cmake`)

- Computed `SRAM_POOL_KB` = `sram_pool_kb_arm` on ARM or
  `sram_pool_kb_riscv` on RISC-V.
- Computed `VRAM_WINDOW_SIZE = VRAM_WINDOW_MB * 1024 * 1024`.
- `kArenaBytes = (frames_kb + sram_pool_kb) * 1024` is the `s_sram` arena.
- Computed `CFG_TLB_MAX_THREAD_BINDS = max_proc_slots (16) * (2 +
  uos_threads_per_proc)` (must be ≤64; `pico2` = 48, WeAct = 64); written to
  `gen/os_config.h` as `TLB_MAX_THREAD_BINDS` and passed as a compile
  definition.
- Computed `CFG_DL_EXIDX_MAX = max(16, 4 * max_proc_slots)` (64 on both
  profiles); this one is passed by `CMakeLists.txt` as the compile
  definition `DL_EXIDX_MAX` (it is not written into `gen/os_config.h`).
- PSRAM-derived values retained for schema compatibility and written to
  `gen/os_config.h`: `PSRAM_HEAP_BASE`, `PSRAM_HEAP_ROOT_KB` (0 on RISC-V),
  `TLB_PSRAM_SWAP_OFF`; `SRAM_POOL_KB` and `VRAM_WINDOW_SIZE` are also
  generated defines.
- Checks: pins 0..47; `max_procs` 0..16; `guest_max_tasks` 1..8; `l2_tables` 1..256; `vram_window_mb ≤ l2_tables` and
  2..256; `frames_kb`/`frames_min_kb` multiple of 4 (min ≤ frames);
  stacks 1..64 KB; thread-bind
  product ≤64; each pool multiple of 4 KB and ≥
  `default_stack_kb + default_heap_kb + thread_stack_kb`;
  PSRAM app-area/window alignment and ranges; `flash_base`/app-store 4 KB
  alignment and store inside flash; `flash_data_files` 0/1; cache-globals
  multiple of 4 KB and ≥4 KB without PSRAM.
- Linker asserts (`tests/rp2350-unix-lite/unix.ld` and
  `tests/rp2350-unix-mixt/root-rv/unix_rv.ld`):
  - kernel image end ≤ `app_store_base`;
  - ARM `.rv_sup_xip` at `0x102F0000` fits before `app_store_base`;
  - RISC-V µOS++ heap ≥ 48 KB.
- Current image ends (default 64 seeds):
  - `pico2`: ARM `0x100fd9d0`, RISC-V `0x101106b8`;
    `rv_sup_xip` slot `0x102F0000`–`0x10300000`.
  - `weact-rp2350`: ARM `0x100fe4d0`, RISC-V `0x10111228`.

## 4. CMake options (`CMakeLists.txt`)

| Option | Default | Notes |
|---|---|---|
| `BOARD_PROFILE` | `pico2` | `pico2` or `weact-rp2350` (preset sets it) |
| `SYS_KHZ` | `250000` | System clock kHz |
| `SD_SPI_MHZ` | `12` | microSD SPI clock MHz (validated 12) |
| `PICO2_NO_PSRAM` | `ON` | Both profiles no-PSRAM; selects SRAM L2 pool/lean paths |
| `SD_PIO_SDIO` | `OFF` | If `ON`, configuration fails (only SPI0 GPIO16-19 supported) |
| `INTERACTIVE_SHELL` | `OFF` normally, `ON` in presets | Interactive shell vs non-interactive build |
| `EXTRA_DEFS` | empty | Extra compile definitions (`;` list, no `-D`) |
| `APPS` | `all` | `all`, `none`, or space/comma list of built-in/test names (case/`.elf` insensitive) |
| `EXTRA_APPS` | empty | Prebuilt absolute paths (`;` list), seeded under basename |
| `UOS_XPACKS_DIR` | `${PROJECT_SOURCE_DIR}/build/xpacks` | µOS++ + SCL clones root |
| `CMAKE_C_COMPILER` check | — | Must resolve under `<project>/xpacks/.bin/` |

Kernel compile definitions include: `HW_BUILD`, `OS_NCPU=2`,
`OS_USE_SMP_SCHEDULER=1`, `INTERACTIVE_SHELL`, `BOARD_PROFILE_NAME`,
`BOARD_TITLE`, `BOARD_DESC`, `TLB_PSRAM_SWAP_OFF`, `PICO2_NO_PSRAM`,
`TLB_SRAM_L2_TABLES`, `VRAM_WINDOW_MB`, `TLB_MAX_THREAD_BINDS`,
`DL_EXIDX_MAX`, `OS_INTEGER_RTOS_MAIN_STACK_SIZE_BYTES` (16 KB ARM root /
8 KB R-V root), and `EXTRA_DEFS`.

Kernel flags: `-O2 -g3 -ffunction-sections -fdata-sections -Wall -Wextra
-Wno-unused-parameter -fmacro-prefix-map=...`, C `-std=gnu11`, C++
`-std=gnu++20 -fno-exceptions -fno-rtti -fno-use-cxa-atexit`. Link:
`-nostartfiles -Wl,--gc-sections`, root linker script, map file,
`--specs=nano.specs`, `-Wl,--no-warn-rwx-segments`, linker defs
`__os_app_store_base=${CFG_APP_STORE_BASE}`,
`__os_flash_len=${CFG_FLASH_BYTES}`. Libraries linked: kernel objects,
`tlb-smmu::tlb-smmu`, `micro-os-plus::board`, `m`, `scl::reloc`, full
`libsupc++.a` (RISC-V with `--wrap=_Unwind_Find_FDE`).

ISA flags:
- ARM kernel/board: `-mcpu=cortex-m33 -mthumb -mfloat-abi=hard
  -mfpu=fpv5-sp-d16`; apps add `-mlong-calls -Os -ffreestanding -nostdlib
  -fno-pic`, no exceptions/RTTI by default.
- RISC-V kernel/board: `-march=rv32ima_zicsr_zifencei_zba_zbb_zbs_zbkb_zca_zcb_zcmp
  -mabi=ilp32 -mcmodel=medany` (link `-march=rv32imc_zicsr_zifencei -mabi=ilp32`);
  apps: `-march=rv32imc_zicsr_zifencei_zba_zbb_zbs -mabi=ilp32
  -mcmodel=medany -mno-relax -msmall-data-limit=0
  -fno-asynchronous-unwind-tables -fno-unwind-tables`

## 5. Generated files and build outputs (`build/<preset>/`)

| Path | Produced by | Contents |
|---|---|---|
| `gen/os_config.h` | `cmake/os-config.cmake` | profile `#define`s + derived defines |
| `gen/seed_apps.h` (ARM) / `gen/seed_apps_rv.h` (RV) | `cmake/seed-apps.py` via `cmake/guest-apps.cmake` | supervisor bytes, 64 seeded files arrays, `g_seed_apps[]`, `SEED_NAPPS` |
| `gen/uos_exports.S` | `cmake/gen-uos-exports.py` | sorted µOS++ export table (`g_uos_exports[]`, `g_uos_exports_count`) |
| `apps/*.ELF`, `apps/*.LIB` | `app_elf()` / `app_lib()` / `math_lib()` | stripped relocatable app/library objects |
| `apps/*.elf.full`, `apps/*.lib.full` | same rules | intermediate unstripped objects |
| `apps/rv_sup.bin`, `apps/rv_sup_xip.bin`, `apps/arm_sup.bin` | `sup_bin()` | guest supervisor SRAM binary (and RV XIP runtime) |
| `apps/loc-arm.txt`, `apps/loc-rv.txt`, `apps/rv_sup_fde/` | `gen-lib-loc.py` / `rv_sup` extraction | localization symbol lists; extracted `unwind-dw2-fde.o` with renamed malloc/free |
| `apps/libunix-arm/`, `apps/libunix-rv/` | custom commands in `guest-apps.cmake` | libunix objects/archive, libgcc-app-*.a |
| `rp2350-unix-lite.elf` / `rp2350-unix-mixt-rv.elf` | final link | flashable image |
| `rp2350-unix-lite.map` / `rp2350-unix-mixt-rv.map` | linker `-Map` | memory map / `__flash_image_end` |

`cmake/seed-apps.py` limits: with the flash app cache enabled, app
`1..(APP_STORE_MB*1024*1024)` bytes (`pico2`: 1,048,576; WeAct:
12,582,912); library `1..1,048,576` bytes; FAT name regex
`[A-Za-z0-9_-]+(\.[A-Za-z0-9_-]+)?`, length ≤63, no duplicate and not
`README.TXT`.

## 5.1 Memory map and placement (current code)

- **Main SRAM:** RP2350 520 KB at `0x20000000`; linker `RAM` is 496 KB on
  ARM root (`0x20000000`..0x2007BFFF) and 488 KB on RISC-V root
  (`0x20000000`..0x20079FFF). Top SRAM is reserved for Core 1 guest:
  - `rv_sup` (ARM root): 8 KB at `0x2007C000` (entry `0x2007C200`);
    `arm_sup` (RISC-V root): 20 KB at `0x2007A000`;
  - shared RPC mailbox: 1 KB at `0x2007F000`;
  - guest supervisor stack top: `0x20080000` (3 KB).
  - ARM root `rv_sup_xip`: 64 KB flash slot at `0x102F0000` (`.rv_sup_xip`
    in ARM kernel image; `rv_sup` C++ runtime).
- **SRAM MMU tables/frames:** 48 tables × 2 KB = 96 KB (`g_l2_sram`,
  `TLB_SRAM_L2_TABLES=48`: 32 for the 32 MB window plus per-space L1/VMA
  tables); shared SRAM arena `(frames_kb + pool_kb) × 1024` with TLB floor
  `frames_min_kb` 64 KB: pico2 224 KB ARM / 192 KB RV (56/48 frames when the
  pool is empty), WeAct 224 KB ARM / 192 KB RV (56/48 frames). Pools
  160/128 KB (pico2) / 160/128 KB (WeAct); both reserve 24 KB SRAM cache-globals region. Fixed shared data window is 4 MB
  at `0x61B00000`–`0x61EFFFFF` (page 0 = per-process `__unix_sys`, fixed
  code/data into a 32 MB window whose top 1 MB is SHM at `0x61F00000`).
- **Virtual VRAM:** 32 MB window `0x60000000`–`0x61FFFFFF` (`vram_window_mb`
  = `l2_tables`), private per-ASID above; top 1 MB SHM region at
  `0x61F00000`–`0x61FFFFFF` (global ASID 0, named segments + trailing guard
  page, max 16 segments, name <24 chars). The kernel's `g_kbuf_vram`
  `.vram_bss` scratch is 1 MB, demand-zero mapped in VRAM; `.vram_data` is
  mapped direct/CoW from its flash load image via `__vram_data_load__`
  (auto-mapped at `tlb_uos_smp_init`; neither `.vram_*` occupies SRAM).
- **App memory:** active streamed flash cache keeps code/ordinary
  libraries in the `FK_APP` flash extent and globals/lib_hdr in the 24 KB
  SRAM cache-globals region; the app pool block supplies declared heap +
  main stack. Code runs only from flash (no RAM loader). Second-thread stack is a
  separate pool block taken at `sys_thread_create`/freed at join. Native
  app heap can grow from the SRAM pool via up to 7 xheap regions when
  allocations fail (`kHeapGrowRegions=7`, min 8 KB doubling; no PSRAM heap
  area here); guest heap starts fixed and grows via `RV_RPC_HEAP_GROW` (up
  to 4 regions). Keep multi-KB buffers in VRAM via `mmap`/`sys_vmalloc`,
  not stack/heap.
- **Flash:** pico2 4 MB `0x10000000`–`0x103FFFFF`, kernel image ends
  `0x100fd9d0` (ARM) / `0x101106b8` (RV), `rv_sup_xip` slot
  `0x102F0000`–`0x10300000`, app store `0x10300000`–`0x103FFFFF` (1 MB).
  WeAct 16 MB `0x10000000`–`0x10FFFFFF`, kernel ends `0x100fe4d0` /
  `0x10111228`, app store `0x10400000`–`0x10FFFFFF` (12 MB).
- **SD:** Partition 1 FAT32 (4 MiB aligned, type 0x0C label RP2350DATA),
  Partition 2 optional raw swap 1 GB type 0x82 (cleaned at boot;
  `scripts/format-sdcard.sh /dev/sdX [swap_mib=1024]`, swap 16..1024 MiB).
- **Process slots / guests:** `max_procs` = 3 pico2 / 5 WeAct; guest mailbox
  `tasks[GUEST_MAX_TASKS]` matches slots; one guest task per slot index;
  process descriptor ~0.9 KB each, from the pool; `DL_EXIDX_MAX` = 4 × `MAX_PROC_SLOTS` = 64.

## 6. Seeded files (`APPS=all`, 64 files; `--all` adds `bigcpp` and its 3 libraries per ISA: 72)

- 14 built-ins: `hello`, `vmem`, `smp`, `prod`, `cons`, `quiet`, `case`
  × ARM/RISC-V.
- 6 solvers: `mat-arm.elf`, `mat-riscv.elf`, `smp_mat_clean_arm.elf`,
  `smp_mat_clean_rv.elf`, `smp_mat_cpp_arm.elf`, `smp_mat_cpp_rv.elf`.
- 2 serial SHM apps: `shm_cpp_prod-arm.elf`, `shm_cpp_cons-riscv.elf`.
- 16 shared-library test apps × ARM/RISC-V: `sa`, `sb`, `sh-cppsh`, `cb`,
  `shx`, `myl-fmif-myl1-myl2`, `pc-prov-cons`.
- 26 `.lib` fixtures × ARM/RISC-V: `shp`, `shq`, `shc`, `cppsh`, `cbk`,
  `fmif`, `myl1`, `myl2`, `prov`, `cons`, `m`, `alt1`, `alt2` (13 per ISA).
- `README.TXT` is additionally written at boot and is not counted among 64.
- Only selected `APPS` are compiled/embedded; `shell.sh --test` implies
  `APPS=all`; `shell.sh` always passes `-DAPPS`/`-DEXTRA_APPS`.

## 7. `shell.sh` options and modes

- Build/flash: `--board pico2|weact-rp2350` (alias `--profile`),
  `--root arm|riscv`, `--sd-mhz N`, `--spi` accepted, `--sdio` rejected,
  `--all`, `--apps "LIST"`, `--app ABS_OR_REL_FILE` (repeatable),
  `--flash`, `--dev /dev/ttyACMx`.
- Attach/terminal: `-a|--attach`, `--mux`, `--pty`, `--test`.
  `--mux/--pty/--test` without `--root` attach to running board without
  build/flash.
- Transfer/commands: `--push FILE [REMOTE]`, `--pull REMOTE [LOCAL]`,
  `--cmd "CMD"`.
- Environment: `DEV`, `SYS_KHZ` (250000), `SD_SPI_MHZ` (12),
  `SD_PIO_SDIO` (0), `OPENOCD` (`xpacks/.bin/openocd`). `shell.sh` exports
  `MMU_BOARD_PROFILE` (board profile name) for `xfer.py`, which reads the
  selected `os_config*.json` for the push size limit (min of the two SRAM
  pools = 128 KB on both boards; board RX may return its own limit).
- Root aliases: `arm|ARM`, `riscv|rv|RV32`; board aliases:
  `pico2|PICO2*|pico2-rp2350`, `weact-rp2350|weact|WEACT*|rp2350b`.
- `shell.sh` auto-detects `DEV` from `/dev/serial/by-id/*Raspberry_Pi_Debug_Probe*`
  (OpenOCD is pinned to that probe, `2e8a:000c`), then `/dev/ttyACM*`, else `/dev/ttyACM0`; `--push FILE
  [REMOTE]` breaks into attach mode after transfer; `--pull`/`--cmd` exec
  `xfer.py`; `--app` resolves relative paths from the caller's directory.
- Host tools in `tests/rp2350-unix-mixt/`:
  - `mux.py DEV` (curses split-screen TUI; Ctrl-W/F2/click focus, Ctrl-K
    close exited panes), `mux.py --pty [--slots N] DEV` (Linux PTYs under
    `/tmp/rp2350-root` + `tty1..N`), `mux.py --test DEV` (hardware test:
    dynamic mux, nonblocking exec/kill, SHM/ipc0 at `0x61f00000`, headless
    app, keyboard window, 3-app spawn/window close, frame cleanup);
  - `term.py [DEV]` (plain terminal, Ctrl-] or `exit` quits; exclusive
    `TIOCEXCL`); `xfer.py push|pull|cmd DEV ...` (CRC32 transfer, 9600→
    115200 baud bounce to clear XV-Link CDC ring).
  - `test-shell.py [DEV] [--mat]`: reads `free` for frames/window/SHM
    dynamically; checks help/commands/FAT32/apps/`shm_cpp`/14
    shared-library test apps (including fixed-VA `shx`)/`vtest`/line-editing
    and spawned apps; `--mat` adds `mat-arm.elf`, `mat-riscv.elf`,
    `smp_mat_clean_<root>.elf`, `smp_mat_cpp_<root>.elf`. If
    `huge-arm.elf` is on the card it also runs `huge-arm.elf` /
    `huge-riscv.elf` (optional fixture, not in the 64-file default seed;
    normal flash leaves it off the board. Build with
    `make -C tests/rp2350-unix-mixt/huge`; copy both ELFs to FAT32 with a
    card reader or embed with `--app`; `--push` cannot transfer them).
  - `shell.sh --test` (without `--root`) attaches to running board and runs
    `mux.py --test` + `test-shell.py`; with `--root` it builds/flashes first
    and implies `APPS=all`.
- Build behavior: requires xpacks; runs `scripts/clone-deps.sh` if kernel
  clone absent; configures preset with explicit `-DBOARD_PROFILE`,
  `-DSYS_KHZ`, `-DSD_SPI_MHZ`, `-DSD_PIO_SDIO`, `-DINTERACTIVE_SHELL=ON`,
  `-DAPPS`, `-DEXTRA_APPS`; Ninja build; skips flash when root+profile+
  SHA-256 ELF matches `build/.flashed` (unless `--flash`) and does SWD reset;
  OpenOCD uses `interface/cmsis-dap.cfg`, `target/rp2350.cfg`, `FLASHSIZE`
  `0x400000`/`0x1000000`; rescue reset; prints `Verified OK` check.
- `--test` runs `tests/rp2350-unix-mixt/mux.py --test DEV` then
  `tests/rp2350-unix-mixt/test-shell.py DEV`; `test-shell.py --mat` adds long
  solvers.

## 7.1 Source and build-script ownership

| Path | Owns |
|---|---|
| `CMakeLists.txt` | compiler/toolchain guards, options, µOS++/SCL subdirs, OS object lib, `gen/uos_exports.S` (from `cmake/gen-uos-exports.py`), final link |
| `CMakePresets.json` | `base` + `arm`/`riscv`/`weact-arm`/`weact-riscv` presets (Ninja, PATH, `INTERACTIVE_SHELL=ON`, profile, toolchain, binary dir) |
| `cmake/toolchains/*.cmake` | cross-compiler discovery (`CMAKE_SYSTEM_PROCESSOR`, `CMAKE_TRY_COMPILE_TARGET_TYPE=STATIC_LIBRARY`, tool paths) |
| `cmake/os-config.cmake` | JSON → `CFG_*` + `gen/os_config.h`, derived values, validation, configure dependency |
| `cmake/board-rp2350-arm.cmake` | ARM board INTERFACE: cortexm-pico2 `glue/{multicore,psram,uart}.cpp`, `src/{clocks,led,init-fini-stubs,boot.S,interrupt-vectors.S}`, `board-tests/cortexm/syscalls.c`, pins/clock/defs/CPU flags (`-fsigned-char`) |
| `cmake/board-rp2350-riscv.cmake` | RISC-V board INTERFACE: riscv-pico2 `src/{board,clocks,led,multicore,uart,image-def.S,secondary.S}`, `root-rv/include` first, pins/clock/defs/arch/link flags |
| `cmake/guest-apps.cmake` | both-ISA compiler lookups, libunix + libgcc-app archives, `sup_bin`, `app_elf`, `app_lib`, `math_lib`, APPS/EXTRA_APPS filtering, seed header rule |
| `cmake/seed-apps.py` | embeds supervisor/XIP arrays, seeded app/lib arrays, validates FAT name/size/duplicates |
| `cmake/gen-uos-exports.py` | generates sorted `g_uos_exports[]`/count from µOS++ kernel objects (`nm`) |
| `cmake/gen-lib-loc.py` | generates `--localize-symbols` list for `.lib` builds |
| `tlb_smmu/CMakeLists.txt` | `tlb-smmu::tlb-smmu` INTERFACE: core/vma/shm/backend_memory/backend_tiered/ports/flash + ARM `tlb_mpu.c`/`tlb_emulate.c`/`tlb_fault_m33.S`/`rp2350_uos_smp.cpp` or R-V `tlb_pmp_rv.c`/`tlb_emulate_rv.c`/`rp2350_uos_smp_rv.cpp`; `backend_sdcard.cpp` (or `backend_sdio_pio.cpp` if ever enabled) |
| `tests/rp2350-unix-lite/main.cpp` | OS: boot/seeds, shell/PTY/mux, process table/pool, loader/flash store, guest switch/proxy, syscall table, self-test |
| `tests/rp2350-unix-lite/fat32.cpp`, `tests/rp2350-unix-lite/fat32.h` | FAT32 Partition 1 driver (LFN up to `FAT32_NAME_MAX`) |
| `tests/rp2350-unix-lite/unix.ld`, `tests/rp2350-unix-mixt/root-rv/unix_rv.ld` | ARM/RV memory maps, SRAM placement of `tlb_smmu/src/*`, guest reservations, link asserts |
| `tests/rp2350-unix-lite/unix_abi.h`, `libunix/{crt0,sys,stdio,string}.c` | app ABI + libunix implementation |
| `tests/rp2350-unix-lite/apps{,_rv}/`, `tests/rp2350-unix-mixt/solver/`, `libs/` | built-in apps, solvers, library fixtures/tests |
| `tests/rp2350-unix-lite/rv_sup/`, `tests/rp2350-unix-mixt/arm_sup/`, `shared/` | guest supervisors, runtime, mailbox/exports |
| `tests/rp2350-unix-mixt/{mux,term,xfer,test-shell}.py`, `elf-app.mk` | host tools + standalone app Makefile rules |
| `shell.sh` | build/flash/reset/test/push/pull/attach orchestration |
| `scripts/clone-deps.sh` | clones + patches µOS++ + SCL + submodule |
| `scripts/format-sdcard.sh` | MBR FAT32 + swap partition creation (removable whole disk, root; swap 16..1024 MiB) |
| `patches/micro-os-plus-iii/`, `patches/micro-os-plus-iii-riscv/`, `patches/SCL-shared-new/`, `patches/elf32_read_parse-new/` | local dependency patches |

Build dependency notes: editing an app/library source rebuilds its
`.ELF`/`.LIB`, then `gen/seed_apps*.h` via `DEPENDS ${SEED_BINS}`, then the
kernel link; editing `main.cpp`/`fat32.cpp`/`tlb_smmu`/headers rebuilds OS
objects and link; editing `os_config*.json` triggers reconfigure and
`gen/os_config.h`; editing `gen-uos-exports.py` regenerates
`gen/uos_exports.S`; `CMakeLists.txt`/`cmake/*.cmake`/preset changes
reconfigure. `build/.flashed` stores `<profile> <root> <sha256>`.

## 8. Flash/SD/persistence summary

- **Flash pico2 (4 MB):** kernel image at `0x10000000` (~0.94/1.01 MB),
  `rv_sup_xip` 64 KB slot `0x102F0000`, 1 MB app store `0x10300000`–`0x103FFFFF`
  with two 16 KB directory copies at its start, extents for streamed
  `FK_APP`/`FK_LIBSHARE` entries and raw `.lib` copies
  (`FK_LIBFILE`), and the last 4 KB sector as scratch.
  `flash_data_files=0` (`flash put`/data APIs disabled);
  cached globals live in the 24 KB SRAM cache region.
- **Flash weact (16 MB):** kernel ends `0x100fe4d0`/`0x10111228`, same
  `0x102F0000` `rv_sup_xip`, 12 MB app store `0x10400000`–`0x10FFFFFF` for
  `FK_APP`, `FK_LIBSHARE`, `FK_LIBFILE`, `FK_DATA`; cached
  code runs XIP, globals in 24 KB SRAM cache region; `flash put` data files
  enabled.
- **SD Partition 1:** FAT32 (`RP2350DATA`) contains seeded files, logs,
  user files and uploaded files. Partition 2 (optional, type `0x82`, 1 GB)
  is raw VRAM swap; `free`/`vmem` show swap stats; large solvers need it.
- Every boot rewrites seeded names to FAT32; user files with other names
  stay. On both profiles the active streamed cache loads app code from
  FAT32 into a flash extent (globals in 24 KB SRAM cache; heap/stack in
  pool).
