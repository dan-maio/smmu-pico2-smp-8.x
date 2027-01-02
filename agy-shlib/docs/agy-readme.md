---
title: "Agy-ShLib & sym_db — Quick Command Reference"
subtitle: "Build, Test, Shell-Only, Flash & Interactive CLI Commands (Branch agy-tlb-smmu-symdb-8.x — Pico 2 / WeAct & RP2350-PiZero)"
date: "2 January 2027"
---

# 1. Overview

This quick-reference handbook lists every command needed to **build**, **test**, **boot directly into the interactive shell**, **flash over SWD**, and **inspect/maintain the persistent per-ISA microSD symbol database (`sym_db`)** on branch **`agy-tlb-smmu-symdb-8.x`**.

Both repositories share the exact same `agy-shlib/` commands and presets:

| Repository | Target Board | Flash / XIP Store | RAM / Direct SHM / VRAM | SWD Probe (`vid_pid`) | `FLASHSIZE` |
|---|---|---|---|---|---|
| **`mmu-pico2-smp-8.x`** | Raspberry Pi Pico 2 (SRAM-only) | 4 MB / **3.5 MB** | 520 KB SRAM / **2 KB Direct SHM** / **32 MB VRAM** | `0x2e8a 0x000c` | `0x400000` |
| **`mmu-pico2-smp-8.x`** | WeAct RP2350B (`agy-weact-arm`) | 16 MB / **15.5 MB** | 520 KB SRAM / **2 KB Direct SHM** / **32 MB VRAM** | `0x2e8a 0x000c` | `0x1000000` |
| **`cortex-m33-pico2-smp-8.x`** | Waveshare RP2350-PiZero (8 MB PSRAM) | 16 MB / **15.5 MB** | 520 KB SRAM + **8 MB PSRAM** / **512 KB Direct SHM** / **256 MB VRAM** | `0x0416 0x5951` *(XV-Link)* or `0x2e8a 0x000c` | `0x1000000` |

> **Per-ISA microSD symbol databases coexist on the same FAT32 card:**
> - **ARM Cortex-M33 (`EM_ARM = 40`):** `SYMA_A.IDX`, `SYMA_B.IDX`, `SYMA.LOG`
> - **RISC-V Hazard3 (`EM_RISCV = 243`):** `SYMR_A.IDX`, `SYMR_B.IDX`, `SYMR.LOG`

---

# 2. Interactive Shell Only (Skip All Auto-Run Demos & Tests)

## 2.1 RP2350 Hardware Firmware (`-DAGY_SHELL_ONLY=ON`)

Mounts the microSD card, recovers the Flash XIP store, syncs `sym_db`, and drops **immediately** into the UART0 interactive shell (`agy-arm:/# ` or `agy-riscv:/# `) without running boot demos or tests:

```sh
cd agy-shlib

# ARM Cortex-M33 — Interactive Shell Only
cmake --preset agy-shell-arm && cmake --build --preset agy-shell-arm
# Output ELF: ../build/agy-shell-arm/agy-shlib-arm.elf

# RISC-V Hazard3 — Interactive Shell Only
cmake --preset agy-shell-riscv && cmake --build --preset agy-shell-riscv
# Output ELF: ../build/agy-shell-riscv/agy-shlib-riscv.elf
```

You can also enable shell-only mode on any other preset (e.g., WeAct or `agy-psram-arm`):

```sh
cd agy-shlib
cmake --preset agy-weact-arm -B ../build/agy-shell-weact-arm -DAGY_SHELL_ONLY=ON
cmake --build ../build/agy-shell-weact-arm
```

## 2.2 QEMU Cortex-M33 Interactive Shell Only (No Hardware Needed)

Boots emulated Cortex-M33 silicon (`mps2-an505`) with a real FAT32 microSD image straight into `agy-qemu:/# ` without running the automated QEMU test suite (**type `quit`, or press `Ctrl-A` then `X`, to leave QEMU**):

```sh
# SRAM-only (32 MB VRAM) interactive shell
make -C agy-shlib/tests qemu-shell

# 8 MB PSRAM (256 MB VRAM + Tiered Swap) interactive shell
make -C agy-shlib/tests qemu-shell-psram
```

---

# 3. Build & Run Firmware Self-Tests (`-DAGY_BOARD_TEST=ON`)

Embeds all example and regression `.lib`/`.elf` modules into the firmware image. On boot, it seeds the microSD card, runs `sym_db::sync_sd()`, executes all hardware SMP, VRAM, C++20, `libcxx`, cyclic-lib, and `sym_db` checks, reports pass/fail on UART0 (and in SWD SRAM globals `agy_bt_done`, `agy_bt_pass`, `agy_bt_fail`, `agy_bt_stack_left`), and then opens the interactive shell:

```sh
cd agy-shlib

# ARM Cortex-M33 board self-test firmware
cmake --preset agy-arm -B ../build/agy-bt-arm -DAGY_BOARD_TEST=ON
cmake --build ../build/agy-bt-arm
# Output ELF: ../build/agy-bt-arm/agy-shlib-arm.elf

# RISC-V Hazard3 board self-test firmware
cmake --preset agy-riscv -B ../build/agy-bt-riscv -DAGY_BOARD_TEST=ON
cmake --build ../build/agy-bt-riscv
# Output ELF: ../build/agy-bt-riscv/agy-shlib-riscv.elf
```

*(For WeAct RP2350B RISC-V, add `-DBOARD_PROFILE=weact-rp2350`.)*

---

# 4. Standard Firmware Builds (Auto-Demos + Shell)

Builds both the bootable RP2350 firmware ELF **and** the matching SD-card modules (`build/<preset>/sdcard/*.lib` and `*.elf`):

```sh
cd agy-shlib

# Standard ARM / RISC-V (runs boot demos then drops into interactive shell)
cmake --preset agy-arm   && cmake --build --preset agy-arm
cmake --preset agy-riscv && cmake --build --preset agy-riscv

# Additional presets in mmu-pico2-smp-8.x (non-PSRAM repo):
cmake --preset agy-weact-arm && cmake --build --preset agy-weact-arm
cmake --preset agy-psram-arm && cmake --build --preset agy-psram-arm
```

---

# 5. Host PC & QEMU Automated Test Suites

Run on your Linux PC with no RP2350 hardware attached:

```sh
# 1. Host unit + real ARM & RISC-V ET_REL + sym_db + spawn/shm suite (1,844 assertions)
make -C agy-shlib/tests test

# 2. Live ARM Cortex-M33 QEMU hardware emulation (SRAM-only 96/96 + 8 MB PSRAM 98/98)
make -C agy-shlib/tests qemu-test
```

---

# 6. Flashing Over SWD with OpenOCD

Run both commands from the **repository root**. Replace `<ELF>` with the firmware ELF you built (e.g., `build/agy-shell-arm/agy-shlib-arm.elf`, `build/agy-bt-arm/agy-shlib-arm.elf`, or `build/agy-arm/agy-shlib-arm.elf`).

## 6.1 Raspberry Pi Pico 2 (4 MB Flash, Debug Probe `0x2e8a:0x000c`)

```sh
# 1. Rescue reset (clears any previous RISC-V or faulted state cleanly)
./xpacks/.bin/openocd \
  -f interface/cmsis-dap.cfg \
  -c "cmsis-dap vid_pid 0x2e8a 0x000c" -c "adapter speed 2000" \
  -c "set FLASHSIZE 0x400000" -c "set RESCUE 1" \
  -c "gdb port disabled" -c "telnet port disabled" -c "tcl port disabled" \
  -f target/rp2350.cfg -c "init; shutdown"

# 2. Program, verify, and run
./xpacks/.bin/openocd \
  -f interface/cmsis-dap.cfg \
  -c "cmsis-dap vid_pid 0x2e8a 0x000c" -c "adapter speed 2000" \
  -c "set FLASHSIZE 0x400000" -c "set USE_CORE { cm0 cm1 }" -c "set USE_SMP 0" \
  -c "gdb port disabled" -c "telnet port disabled" -c "tcl port disabled" \
  -f target/rp2350.cfg -c "init" \
  -c "targets rp2350.cm0; halt; mww 0x40120158 0; mww 0x40018004 0x01000000; mww 0x40018004 0; rp2350.cm1 arp_examine" \
  -c "reset init" -c "program <ELF> verify" -c "reset run" -c "shutdown"
```

## 6.2 Waveshare RP2350-PiZero (16 MB Flash, XV-Link `0x0416:0x5951`)

Use the exact same two commands, changing `vid_pid` to `0x0416 0x5951` (or `0x2e8a 0x000c` if using a Raspberry Pi Debug Probe) and `FLASHSIZE` to `0x1000000`:

```sh
# 1. Rescue reset
./xpacks/.bin/openocd \
  -f interface/cmsis-dap.cfg \
  -c "cmsis-dap vid_pid 0x0416 0x5951" -c "adapter speed 2000" \
  -c "set FLASHSIZE 0x1000000" -c "set RESCUE 1" \
  -c "gdb port disabled" -c "telnet port disabled" -c "tcl port disabled" \
  -f target/rp2350.cfg -c "init; shutdown"

# 2. Program, verify, and run
./xpacks/.bin/openocd \
  -f interface/cmsis-dap.cfg \
  -c "cmsis-dap vid_pid 0x0416 0x5951" -c "adapter speed 2000" \
  -c "set FLASHSIZE 0x1000000" -c "set USE_CORE { cm0 cm1 }" -c "set USE_SMP 0" \
  -c "gdb port disabled" -c "telnet port disabled" -c "tcl port disabled" \
  -f target/rp2350.cfg -c "init" \
  -c "targets rp2350.cm0; halt; mww 0x40120158 0; mww 0x40018004 0x01000000; mww 0x40018004 0; rp2350.cm1 arp_examine" \
  -c "reset init" -c "program <ELF> verify" -c "reset run" -c "shutdown"
```

> **Note for RISC-V images:** Right after `reset run`, RP2350 switches to Hazard3 RISC-V cores so `cm0` disconnects and OpenOCD may return exit code `1`. As long as OpenOCD printed **`** Verified OK **`**, flashing succeeded and the RISC-V firmware is running on UART0!

## 6.3 Serial Terminal (UART0, 115200 8N1)

```sh
picocom -b 115200 /dev/ttyACM0   # (or /dev/ttyACM1 — Ctrl-A then Ctrl-X to exit)
```

---

# 7. microSD Card Setup & Offline `mk_symdb.py`

Format the microSD card (Partition 1 = FAT32, Partition 2 = 1 GiB raw swap `0x82`) and copy ARM and/or RISC-V modules:

```sh
sudo ./scripts/format-sdcard.sh /dev/sdX 1024
sudo mkdir -p /mnt/rp2350sd && sudo mount /dev/sdX1 /mnt/rp2350sd
sudo cp build/agy-arm/sdcard/*   /mnt/rp2350sd/   # ARM modules
sudo cp build/agy-riscv/sdcard/* /mnt/rp2350sd/   # RISC-V modules (coexist cleanly!)
```

Optionally pre-build the per-ISA symbol database offline on your PC (otherwise firmware builds/syncs it automatically at boot):

```sh
python3 agy-shlib/tools/mk_symdb.py --isa arm   /mnt/rp2350sd/SYMA_A.IDX /mnt/rp2350sd/*-arm.lib   /mnt/rp2350sd/*-arm.elf
python3 agy-shlib/tools/mk_symdb.py --isa riscv /mnt/rp2350sd/SYMR_A.IDX /mnt/rp2350sd/*-riscv.lib /mnt/rp2350sd/*-riscv.elf
sync && sudo umount /mnt/rp2350sd
```

---

# 8. Interactive UART0 Shell Commands (`agy-arm:/# ` / `agy-riscv:/# `)

| Command | Description |
|---|---|
| `ls [pattern]` | List files on FAT32 Partition 1 (supports `*` and `?` globs, e.g., `ls *.lib`) |
| `rm <name \| pattern>` | Delete file(s) from FAT32 (`rm app_gamma-arm.elf`, `rm *.elf`, `rm *`), pruning idle Flash cache entries and tombstoning removed modules in `sym_db` |
| `run <app> [p1 ...] [(lib1, lib2, ...)]` | Load and run an app (short names auto-resolve to `-arm.elf`/`-riscv.elf`). Execution parameters `p1 ... pn` are passed strictly to `main(argc, argv)`; optional shared library names inside `(...)` (comma- or space-separated, e.g. `run app_work p1 p2 (libwork)` or `run app_pair (libpair_a, libpair_b)`) are searched first by `agy::reloc`, with unresolved symbols falling back to `sym_db`. If two libraries have the same name, the one in `(...)` is used; without it, the loader takes one and prints a warning |
| `run -p ...`, `spawn -p ...`, `demo -p ...` | The same commands, and print after the load where each app and library is: code (Flash), data (virtual and real address), and the caches used (`README.md`, section 9.4). `-p` comes before the name of the app |
| `<app> [p1 ...] [(lib1, lib2, ...)]` | Direct shorthand for `run <app> ...` whenever `<app>` exists on the microSD card (e.g. `app_work p1 p2 (libwork)`, `app_pair (libpair_a, libpair_b)`, or `app_alpha`) |
| `spawn [-w\|--wait] <a1> [(l1,...)] <a2> ...` | Launch multiple apps concurrently in the **background** (returns immediately to the prompt; pass `-w` / `--wait` to wait synchronously). Supports space-separated shorthand (`spawn app_alpha (libdsp) app_beta (libdsp)`), single-app flags (`spawn app_prod --forever --seg live_r`), and `;`-separated full per-app params + `(libs)` (`spawn app_prod --count 64 ; app_cons --count 64 --unlink`) |
| `wait [pid \| all]` | Wait for a specific background job `pid` or all active spawned background jobs to finish and print exit codes. **`Ctrl-C` ends the waiting, not the jobs** (also for `spawn -w`) |
| `kill <pid \| name \| all>` | Signal cooperative stop (`agy_should_stop()`) to running background job(s) by PID, app name, or `all` |
| `shm [rm <name> \| clear]` | Inspect Direct Shared RAM (**2 KB** SRAM on non-PSRAM / **512 KB** QMI PSRAM at `0x11180000` on PSRAM) and Virtual TLB SHM (top 1 MB VRAM), unlink a named segment (`shm rm <name>`), or unlink all of them (`shm clear`). A segment that an app still has open loses its name at once and its memory when the last app closes it; `shm` shows it as `(removed, still open)` |
| `demo [app1 app2]` | Concurrent SMP two-app demo (defaults to `app_alpha` + `app_beta`; try `demo app_mt_cpp app_mt_cpp2`) proving single-copy `.lib` sharing and Mode A → Mode B veneers |
| `ps` | Show active & background jobs (`PID`, `ASID`, `STATE`, `LIBS`, `CODE_XIP`, `NAME`) |
| `libs` | Inspect single-copy Flash XIP libraries (`refcount`, CoW VA) and Adaptive SRAM Import Veneer slots |
| `mem` (or `status`) | Print SRAM arena, PSRAM, tiered swap, Flash XIP store, and loader telemetry |
| `symdb` / `symdb status` | Print active ISA (`ARM`/`RISC-V`), active base file (`SYMA_*.IDX` / `SYMR_*.IDX`), generation, indexed `.lib`/`.elf` counts, unique symbols, delta log bytes, lookups/hits, compactions, and the **state**: `complete`, or `NOT COMPLETE` (the card is full or cannot be read: the loader then searches all libraries itself) |
| `symdb dump` (`list`/`show`) | Display the entire symbol database (modules + every exported non-local symbol with its provider list, for example `name[LGF]`) **pausing every 30 lines** (`Enter`/`Space` to continue, `q` to quit) |
| `symdb find <symbol>` | List the `.lib` and `.elf` files (up to 16) exporting `<symbol>` for the active ISA, priority-ordered (`LIB+GLOBAL > LIB+WEAK > APP+GLOBAL > APP+WEAK`) |
| `symdb sync [--crc]` | Synchronize the database with external PC edits on the SD card (`--crc` forces full CRC32 verification of every module: needed after a change on the PC that keeps the size and the place of a file) |
| `symdb compact` | Force immediate A/B compaction of `SYM{A\|R}.LOG` into the alternate `SYM{A\|R}_{A\|B}.IDX` |
| `symdb rebuild` | Delete and cleanly rebuild the active ISA's symbol database from all matching `.lib` and `.elf` files on the card |
| `flash-clear` | Format the persistent Flash XIP store and reset the loader cache (refused while apps are active) |
| `clear` / `help` (or `?`) | Clear terminal screen or print shell help |

**Provider tags shown by `symdb dump`:** three letters in one pair of brackets, as in `libwork-arm.lib[LGF]`. First letter: `L` = library (`.lib`), `A` = app (`.elf`). Second: `G` = `STB_GLOBAL`, `W` = `STB_WEAK`. Third: `F` = `STT_FUNC`, `O` = `STT_OBJECT`, `?` = any other type.

---

# 9. Verified Results (2 January 2027)

| Suite / Board | Architecture | Result | Notes |
|---|---|---|---|
| **Host PC (`make -C agy-shlib/tests test`)** | ARM + RISC-V `ET_REL` | **1,844 passed, 0 failed** | Identical in both repos; includes `agy_shm` (2 KB & 512 KB), `spawn`/`wait`/`kill`/`shm`, `app_prod`/`app_cons`, and `sym_db` (`app_work` **37 → 4**, `app_many` **191 → 126**) |
| **QEMU Cortex-M33 (`qemu-test`)** | ARM SRAM-only | **115 passed, 0 failed** | Real `fat32.cpp` SD image + **2 KB Direct SHM** + 32 MB VRAM; more than 2 KB of the main stack never used |
| **QEMU Cortex-M33 (`qemu-test`)** | ARM 8 MB PSRAM | **117 passed, 0 failed** | **512 KB Direct SHM** + 256 MB VRAM + Tiered Swap; more than 2 KB of the main stack never used |
| **Raspberry Pi Pico 2** (4 MB Flash, SRAM-only) | ARM Cortex-M33 | **72 passed, 0 failed** (before the 12 newest checks) | **2 KB Direct SHM** + `spawn`/`kill`/`shm` IPC; main stack never used: **3,444 B** (of 12,288 B) |
| **Raspberry Pi Pico 2** (4 MB Flash, SRAM-only) | RISC-V Hazard3 | **71 passed, 0 failed** (before the 12 newest checks) | **2 KB Direct SHM** + `spawn`/`kill`/`shm` IPC; main stack never used: **3,120 B** (of 12,288 B) |
| **WeAct RP2350B** (16 MB Flash, SRAM-only) | ARM Cortex-M33 | **84 passed, 0 failed** | **2 KB Direct SHM** + `spawn`/`kill`/`shm` IPC; main stack never used: **3,644 B** (of 12,288 B) |
| **WeAct RP2350B** (16 MB Flash, SRAM-only) | RISC-V Hazard3 | **83 passed, 0 failed** | **2 KB Direct SHM** + `spawn`/`kill`/`shm` IPC; main stack never used: **3,072 B** (of 12,288 B) |
| **Waveshare RP2350-PiZero** (16 MB Flash, 8 MB PSRAM) | ARM Cortex-M33 | **84 passed, 0 failed** | **512 KB Direct SHM** (`0x11180000`) + `spawn`/`kill`/`shm` IPC; main stack never used: **3,644 B** (of 12,288 B) |
| **Waveshare RP2350-PiZero** (16 MB Flash, 8 MB PSRAM) | RISC-V Hazard3 | **83 passed, 0 failed** | **512 KB Direct SHM** (`0x11180000`) + `spawn`/`kill`/`shm` IPC; main stack never used: **3,072 B** (of 12,288 B) |

---

# 10. Full Documentation Map

- **`agy-readme.md` / `agy-readme.pdf`** — This quick command reference.
- **`agy-spawn.md` / `agy-spawn.pdf`** — Multi-app `spawn`/`wait`/`kill`/`ps`/`shm` job control, Direct Shared RAM IPC (2 KB SRAM / 0.5 MB PSRAM), Virtual `tlb_shm`, and `app_prod`/`app_cons` specification & verification.
- **`agy-sym-db.md` / `agy-sym-db.pdf`** — Complete architecture, binary format, per-ISA isolation, compaction algorithms, and benchmarks for `agy::symdb::sym_db`.
- **`readme-agy-shared.md` / `readme-agy-shared.pdf`** — Full clone-to-run build, deployment, and troubleshooting guide.
- **`agy-shared-lib.md` / `agy-shared-lib.pdf`** — Deep architectural specification of single-copy `ET_REL` shared libraries, Adaptive SRAM Veneers, `libtlb_smmu`, and 5-layer caching.
- **`aby-summary.md` / `aby-summary.pdf`** — Plain-English executive summary with and without PSRAM.
- **`cpp-agy.md` / `cpp-agy.pdf`** — Writing new C++ modules/tests, rules/limits, and full test inventory.
- **`agy-shlib/README.md` / `README.pdf`** — The full guide from cloning to running: PC, QEMU, SD card, board; the shell only, all tests, or one chosen test; every shell command with examples.
