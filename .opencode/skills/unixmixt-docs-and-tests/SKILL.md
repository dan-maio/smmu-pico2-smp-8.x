---
name: "UnixMixt Documentation and Test Maintenance"
description: "Keep RP2350-UnixMixt documentation, figures, PDFs, seed/app/library counts and flash image-end addresses consistent for the no-PSRAM pico2 and weact-rp2350 profiles; run the Linux host portability gate and guide board tests (mux.py --test, test-shell.py, shell.sh --test) without touching hardware unless authorized. Use for docs/PDF/figure updates, count/address bookkeeping, image changes, host tests, test scripts and release/commit checks."
---

> **Pico 2 / WeAct port note:** This repository builds two no-PSRAM board
> profiles from one source: `pico2` (default, 4 MB flash) and
> `weact-rp2350` (16 MB flash). Authoritative profile values and commands are
> in `.opencode/skills/pico2-unixmixt-dev/SKILL.md`, `README-PICO2.md` and
> `docs/code_organization_and_build.md`. Current profile values override any
> upstream PSRAM text retained in imported design notes.

# UnixMixt Documentation and Test Maintenance

Repository: `/home/dan/Downloads/PICO2/mmu-pico2`
(branch `code-in-flash`). For OS/app changes also load
`unixmixt-dyn-dev` (and `unixmixt-portable-app` for apps/libraries).

## 1. Documentation map

| Path | Contents / when to update |
|---|---|
| `README-PICO2.md` | Primary no-PSRAM port summary: both profiles, memory/flash/SD, build/flash/test commands, limits, validation, optional `huge` fixture |
| `docs/big_code_and_data.md` | Code only in flash, big data in VMEM, libraries from the SD card; the `bigcpp` test and its benchmarks |
| `README.md` | Full upstream-derived README adapted to both profiles: build/options, `os_config*.json`, shell/test usage, app list/counts, folder layout, troubleshooting |
| `BUILD_AND_TEST_COMMANDS.md`, `BUILD_AND_TEST_COMMANDS.pdf` | Full build/flash/test command reference for both profiles |
| `docs/code_organization_and_build.md` | Source tree, CMake/profile JSON pipeline, generated files, app/library/supervisor build rules, `.opencode` catalog |
| `summary.md`, `PIC.md`, `example.md`, `execution_steps.md` | Condensed/worked-reference docs (imported upstream analysis sections are explicitly marked reference; keep current-profile facts synced) |
| `docs/ABSTRACT.md`, `docs/ABSTRACT_explained.md` | Executive/explained overview, SMMU/OS/memory tables, seeded app/library lists, glossary |
| `docs/TLB-SMMU-MIXT.md` | Full OS handbook: roots/profiles, guests, shell, mux, SMMU, build/OpenOCD, writing apps, troubleshooting |
| `docs/new_app.md` | App rules, host portability, build categories, `exec`/streamed flash cache/data files, C++/EH, µOS++ API, `UNIX_APP_NEEDS`, troubleshooting |
| `docs/cpp_apps_design.md` | ELF app/loader `scl::reloc`, C++ runtime, ARM/RISC-V and native/guest, memory, tests |
| `docs/elf_combinations.md` | Four ISA/root combinations and limits §9 |
| `docs/libraries.md` | `.lib` build/rules, shared units, flash store/cache, newlib, no-PSRAM layout, fixtures/tests |
| `docs/psram_flash_apps_design.md` | Flash writer/code cache/data files/store; active no-PSRAM layouts near the top, upstream PSRAM design retained and marked reference |
| `docs/dynamic_design.md` | Dynamic memory/count analysis; imported reference, current profile facts in top note / §10.5 |
| `PIC.md` | Shared-library PIC/GOT/PLT/`scl::static` analysis and ARM/RISC-V strategies; current fixed-VA window is 4 MB at `0x61B00000`–`0x61EFFFFF` |
| `tests/rp2350-unix-mixt/host/README.md` | Host portability gate and shim rules |
| `tests/rp2350-unix-mixt/shm_cpp/README.md` | C++ SHM pair example |
| `docs/figures/*.svg`, `docs/figures/make-figures.py`, `docs/figures/make-app-workflow*.py` | Memory maps and workflow SVGs/PNGs; regenerate when layout/addresses/labels change |
| `diagrams/*.dot`, `diagrams/*.svg`, `execution_steps_figures/*.svg` | DOT/SVG diagrams used by `example.md`/`execution_steps.md`; keep labels in sync (no generator for hand-drawn SVGs) |
| `docs/build-pdf.sh`, `docs/pdf-style.typ` | PDF generator (pandoc + Typst); docs loop also includes `dynamic_design`; every `.md` has a tracked PDF |

Keep detailed references in:
`../pico2-unixmixt-dev/references/configuration-and-build-reference.md` and
`../unixmixt-dyn-dev/references/*` (the dyn-dev references retain upstream
PSRAM numbers in places — cross-check with the pico2 reference and selected
JSON before copying).

**Stale-doc caution:** `summary.md`, `PIC.md`, `dynamic_design.md` and
`psram_flash_apps_design.md` retain upstream PSRAM analysis; mark it clearly
and never let upstream values (`0x6F000000`, 15 MB, 256 MB, 92 files,
`max_procs=6`, `rv_sup_xip@0x103F0000`, etc.) appear as current profile
facts. Every `.md` has a tracked PDF next to it: after `sh docs/build-pdf.sh`
commit the PDFs whose Markdown changed and restore the others
(`git checkout -- X.pdf`).

## 2. Source of truth for numbers and addresses

1. `os_config.json` (`pico2`) and `os_config-weact-rp2350.json`
   (`weact-rp2350`) + `cmake/os-config.cmake` → generated
   `build/<preset>/gen/os_config.h` and `CFG_*`; `xfer.py` reads the selected
   JSON for limits.
2. Build all four presets (`arm`, `riscv`, `weact-arm`, `weact-riscv`), then
   read actual:
   - `__flash_image_end`, `__StackTop`, `_Heap_Begin`/`_Heap_Limit` from
     maps/`nm` in `build/<preset>/`;
   - `rv_sup_xip` address/size, supervisor bins in `build/<preset>/apps/`;
   - `SEED_NAPPS` + generated arrays in `build/<preset>/gen/seed_apps*.h`;
   - app/library lists from `tests/rp2350-unix-mixt/libs/Makefile`,
     `cmake/guest-apps.cmake`, and README §7.7.
3. Current baseline (verified 19 Dec 2026):
   - `pico2`: 4 MB flash, app store 1 MB at `0x10300000`, `flash_data_files=0`,
     `flash_cache_globals_kb=24`; 3 processes / 3 guest tasks; defaults
     8 KB stack / 4 KB heap / 2 KB thread stack; `uos_threads_per_proc=1`;
     configured pools 160 KB ARM / 128 KB RISC-V ; arena 224 KB ARM / 192 KB RV
     (56/48 × 4 KB frames idle; floor 64 KB); 48 page tables = 96 KB;
     32 MB window, fixed shared-VA data window 4 MB
     `0x61B00000`–`0x61EFFFFF`, SHM at `0x61F00000`; image ends ARM
     `0x100fd9d0`, RV `0x101106b8`; ARM spare 16,376 B; RV heap 49,584 B
     (link assert ≥48 KB).
   - `weact-rp2350`: 16 MB flash, app store 12 MB at `0x10400000`,
     `flash_data_files=1`,
     `flash_cache_globals_kb=24`; 5 processes / 5 guest tasks; defaults
     12/6/3 KB; `uos_threads_per_proc=2`; configured pools 160/128 KB ; arena
     224 KB ARM / 192 KB RV (56/48 frames); same 48 tables/32 MB window;
     image ends ARM `0x100fe4d0`, RV `0x10111228`; ARM spare 16,216 B;
     RV heap 49,456 B.
   - Both: 520 KB SRAM, no PSRAM, microSD SPI0 GPIO16–19 @12 MHz, UART0
     GPIO0/1, LED GPIO25, `PICO2_NO_PSRAM=1`; `rv_sup.bin` 6,140 B at
     `0x2007C000`, `rv_sup_xip.bin` 38,320 B at `0x102F0000` (ARM roots),
     `arm_sup.bin` ~20 KB (20,224 B `pico2` / 20,228 B WeAct) at
     `0x2007A000` (20 KB slot), mailbox `0x2007F000`, stack top `0x20080000`.
   - Seed set (`APPS=all`, default): 64 files = 14 built-in apps (7 × 2
     ISAs) + 6 mat/smp_mat solvers + 2 `shm_cpp` apps + 16 shared-library
     test apps (`sa`, `sb`, `sh-cppsh`, `cb`, `shx`, `myl`, `pc`, `alt` × 2 ISAs)
     + 26 `.lib` fixtures (13 per ISA); `README.TXT` separate.
   - Optional `huge` fixture (`tests/rp2350-unix-mixt/huge/`) is NOT in the
     64-file seed: 8,000 functions + 32,768-word table; loaded ~306,944 B
     ARM / ~363,614 B RISC-V; files 587,388 B / 687,192 B. Build with
     `make -C tests/rp2350-unix-mixt/huge`; put on board by copying both
     ELFs to FAT32 Partition 1 root with a card reader or seeding with
     `--app` (changes image ends); `--push` is capped at 128 KB on both
     boards. `test-shell.py` runs both optional checks only when
     `huge-arm.elf` is present on the card; the Linux host gate always runs
     the portable host `huge` binary.
   - Host gate: 44 passed / 0 failed (includes `huge`; includes `shm_cpp`,
     solvers, library fixtures/test apps).
   - Board validation on WeAct RP2350B: all four profile/root images boot;
     `mux.py --test` 19/19 and `test-shell.py` 48/48 default
     (`weact-arm`, `weact-riscv`, `pico2-arm`, `pico2-riscv`). `test-shell.py` checks
     `free` frames 56/56 ARM, 48/48 Pico 2 RV, 48/48 WeAct RV idle, SHM
     `0x61f00000`, `shm_cpp`, `shx`/14 shared-library app tests; `--mat`
     adds solvers.
- Code runs only from flash (no RAM loader, no code paging, no overlays);
  the `bigcpp` test (`tests/rp2350-unix-mixt/bigcpp/`, seeded by `--all`)
  covers big code, big data in VMEM and libraries from the SD card.
4. Do not silently change counts/paths in only one file: grep old values
   and update all affected docs, figure scripts, SVGs/PNGs and PDFs.

## 3. Documentation change workflow

1. Edit Markdown/DOT/Python SVG sources, not generated PDFs/SVGs by hand.
   For code/config changes, build first, then sync docs.
2. Update all relevant docs/figures when behavior/numbers/addresses change:
   - image ends/seed counts/profile config: grep old addresses/counts across
     `README*.md`, `example.md`, `execution_steps.md`, `summary.md`,
     `PIC.md`, `docs/*.md`, `.opencode/`, `docs/figures/*`, `diagrams/`,
     `execution_steps_figures/`;
   - new/changed shell command/API/app/library: update README-PICO2,
     README, `new_app.md`, `libraries.md`, `psram_flash_apps_design.md`/
     `dynamic_design.md` notes, `PIC.md` if PIC.
3. Regenerate figures:
   - `python3 docs/figures/make-figures.py` (memory maps, slot layouts,
     pool block, `*.dot` in docs/figures);
   - `python3 docs/figures/make-app-workflow.py`; convert updated
     SVGs to PNGs with `rsvg-convert` if PNGs are tracked;
   - `for f in diagrams/*.dot; do dot -Tsvg "$f" -o "${f%.dot}.svg"; done`
     (hand-drawn SVGs such as `diagrams/crossisa.svg`,
     `execution_steps_figures/*.svg` need direct sync);
   - inspect `git diff` for generated figures/layout overflow.
4. Regenerate PDFs using `docs/build-pdf.sh` or the same pandoc/Typst
   options. Commit the PDFs whose Markdown changed; restore the
   others. Check pages/text with `pdfinfo`/`pdftotext`.
5. Check text diff:
   `git diff --check -- '*.md' '*.sh' '*.py' '*.c' '*.cpp' '*.h' '*.cmake' '*.dot' Makefile`
   — do **not** run `git diff --check` across binary PDFs/PNGs.

## 4. Tests and commands

### Host-Linux portability gate (run locally)

```sh
make -C tests/rp2350-unix-mixt/host          # build apps, .so fixtures, test apps
make -C tests/rp2350-unix-mixt/host test     # run full gate (44 passed / 0 failed)
```
- `host/unix_host.h` maps libunix: guard `#ifdef __linux__` →
  `host/unix_host.h`, `#else` → `unix.h`; host shim provides pthreads,
  POSIX SHM `/dev/shm/unixmixt_*`, `mmap` `MAP_FIXED` as hint, memory
  copy, files cwd, flash data files from cwd, signal stop, raw tty stdin
  for key input in shm_cpp; not an MMU/guest emulator.
- `run_host_tests.py` tests finite/signal apps (including `huge`),
  SHM pairs, `shm_cpp` producer/consumer loop + timeout reply + `'x'` exit
  paths, solvers (incl. 1000×1000), library fixtures/test apps.
- Editing host app/library sources may require adding to `host/Makefile`
  and `run_host_tests.py`; run `python3 -m py_compile` on edited Python.

### Target builds (all four required after firmware/app/lib/config changes)

```sh
cmake --preset arm         && cmake --build --preset arm -j4
cmake --preset riscv       && cmake --build --preset riscv -j4
cmake --preset weact-arm   && cmake --build --preset weact-arm -j4
cmake --preset weact-riscv && cmake --build --preset weact-riscv -j4
```
- Optional full standalone/lib build: `make -C tests/rp2350-unix-mixt/huge`,
  `make -C tests/rp2350-unix-mixt/libs`, etc; `shell.sh --all` seeds the
  64 CMake built-ins plus `bigcpp` and its 3 libraries per ISA (76 files).
- Inspect images with `xpacks/.bin/{arm-none-eabi,riscv-none-elf}-size`,
  `readelf`, `nm`, map files; check `__flash_image_end` and `rv_sup_xip` fit
  below `app_store_base` / linker asserts.

### Board tests (hardware; user-run unless explicitly authorized)

- Serial port exclusive: close `mux`/`pty`/other readers; one program on
  the Raspberry Pi Debug Probe's (CMSIS-DAP) UART. Board is WeAct RP2350B (16 MB) unless user says
  otherwise; `--board pico2` exercises the 4 MB profile on the same pins.
- Build/flash/run:
  ```sh
  ./shell.sh --board weact-rp2350 --root arm --mux
  ./shell.sh --board weact-rp2350 --root riscv --mux
  ./shell.sh --board weact-rp2350 --root arm --test
  ./shell.sh --board weact-rp2350 --root riscv --test
  ./shell.sh --board pico2 --root arm --test
  ./shell.sh --board pico2 --root riscv --test
  ./shell.sh --test                 # running board only, no build/flash
  ./shell.sh --push file.elf        # serial copy, no reflash (≤128 KB)
  ./shell.sh --cmd "free"
  ```
- `--test` = `mux.py --test` (19/19 on WeAct: windows per app, dynamic
  exec/kill, SHM `ipc0` at `0x61f00000`, headless `/XXX.TXT`, keyboard
  `case`, dynamic free-frame check) then `test-shell.py` (48/48 default): shell/FAT32,
  hello/wait, smp kill, prod+cons `shm_cpp`, vtest 1 MiB, ps/free, SHM at
  `0x61f00000`, line editing, `shx`/14 shared-library app tests, concurrent
  `cb`+`shx`; `--mat` adds 3 long solvers; optional `huge`
  adds 2 checks when huge ELFs are on the card).
- `shell.sh --test` automation can lose typed input during flash erase;
  do not type during cache fill/park (up to ~81 ms sector erase measured).
- In `--mux`, panes have independent scrollback (PgUp/PgDn/wheel) and
  focus (Ctrl-W/F2/click); focus the app pane before pressing `'x'` for
  `shm_cpp`; plain shell input goes to root shell.
- When tests are authorized, run them and report exact output/logs;
  otherwise do not claim a board pass without user-reported output; provide
  exact commands and expected `[PASS]`/summary markers.

## 5. Commit / release checks

- Branch `code-in-flash`; commit/push on `origin` when the task
  changes the repo (follow user scope; do not push unrelated work).
  Current target copies `/home/dan/Downloads/PICO2/mmu-pico2`; do not modify
  the source repo `micro-os-tlb-smmu-code-reloc-dyn/`.
- Preserve unrelated modified files; never delete stale backup dirs.
- Before finishing:
  - host gate + builds if applicable;
  - Python syntax checks for edited scripts (`python3 -m py_compile`);
  - text diff check only;
  - PDFs/figures regenerated and consistent with Markdown; no stale
    addresses/counts;
  - `git status --short` clean except intended/untracked user files;
  - concise report of changed files, tests run/results, current addresses
    if changed, and remaining board commands.
