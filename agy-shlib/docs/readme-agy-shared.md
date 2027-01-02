---
title: "Agy-ShLib: Complete Build & Execution Guide (From Clone to Run)"
subtitle: "Step-by-step instructions for branch agy-tlb-smmu-symdb-8.x (patch-free smp-8.1 + persistent SD symbol DB) on Raspberry Pi Pico 2 & WeAct RP2350B — with PSRAM extension comparison"
date: "2 January 2027"
---

# 1. What Is `Agy-ShLib`?

**`Agy-ShLib`** (implemented in `agy-shlib/` on branch **`agy-tlb-smmu-symdb-8.x`**, built on `agy-tlb-smmu-shared-8.x`) is a minimal, bare-metal SMP runtime for the **RP2350** (ARM Cortex-M33 and RISC-V Hazard3) that gives a tiny microcontroller four capabilities normally reserved for desktop Linux systems:

1. **Single-copy shared libraries from pure relocatable ELF files (`ET_REL`):** Every shared library (`.lib`) and application (`.elf`) is compiled with `-fno-pic -r` (no `-fPIC`, no `-shared`, no GOT/PLT). Each `.lib` is linked **once** into **one** persistent QSPI Flash XIP slot and shared by every app — sequentially or concurrently — while each app gets its own Copy-on-Write (CoW) private copy of writable library globals at fixed virtual address `0x61B01000+`.
2. **All-to-all external symbols and reciprocal C++ virtual classes:** Apps call into libraries, libraries call back into apps, and both directions support full C++ virtual classes (`lib` base overridden by `app`, **and** `app` base overridden by `lib`). Unresolved app callbacks inside a single-copy library bind through **Adaptive SRAM Import Veneers** (16-byte trampolines in SRAM that run in ~12 ns for one active app and switch automatically to per-ASID dispatch for concurrent apps, with zero Flash rewrites).
3. **Extended virtual data (`libtlb_smmu`) + 5-layer caching + unified dynamic SRAM/PSRAM:** A single unified memory manager (`mem_mgr`) manages all free internal SRAM dynamically as elastic 4 KB TLB frames (32 MB virtual data backed by SD swap on base Pico 2) and automatically activates an **8 MB QMI PSRAM** tier (expanding to **256 MB VRAM** + fast Tier-1 PSRAM swap) whenever a PSRAM board is detected at boot.
4. **Persistent per-ISA microSD symbol database (`agy::symdb::sym_db`):** A power-fail-safe Mini-LSM database (`SYMA_A/B.IDX` + `SYMA.LOG` for ARM; `SYMR_A/B.IDX` + `SYMR.LOG` for RISC-V) indexing **all defined non-local symbols** of up to 256 `.lib`/`.elf` modules per ISA. Used as a last-resort fallback in `agy::reloc` (cutting cold-load SD opens by up to **9.25×**), with automatic mount sync, lazy CRC self-healing, and interactive `symdb` shell commands (including a 30-line paged terminal viewer). See `agy-sym-db.md` / `agy-sym-db.pdf`.

## Patch-Free `smp-8.1` Foundation

Branch `agy-tlb-smmu-symdb-8.x` is based on the updated **`smp-8.1`** branch (`0e1dc3f`), where all µOS++ IIIe SMP and RP2350 patches have been upstreamed. **`scripts/clone-deps.sh`** clones pinned commits of µOS++ IIIe, Cortex-M/RISC-V ports, RP2xxx device support, and `SCL-shared-new` into `build/xpacks` with **zero local patches applied**, and `agy-shlib/CMakeLists.txt` runs it automatically during CMake configure.

---

# 2. Hardware, Wiring & Host Prerequisites

## Supported Boards in This Repository (`mmu-pico2-smp-8.x`)

| Preset | Target Board | Flash / XIP Store | RAM / VRAM | microSD |
|---|---|---:|---|---|
| **`agy-arm`** | Raspberry Pi Pico 2 (ARM Cortex-M33) | 4 MB / **3.5 MB** | 520 KB SRAM / **32 MB VRAM** | SPI0 25 MHz, or 12 MHz if the test at the start fails |
| **`agy-riscv`** | Raspberry Pi Pico 2 (RISC-V Hazard3) | 4 MB / **3.5 MB** | 520 KB SRAM / **32 MB VRAM** | SPI0 25 MHz, or 12 MHz if the test at the start fails |
| **`agy-weact-arm`** | WeAct RP2350B (ARM Cortex-M33) | 16 MB / **15.5 MB** | 520 KB SRAM / **32 MB VRAM** | SPI0 25 MHz, or 12 MHz if the test at the start fails |
| **`agy-psram-arm`** | RP2350B + 8 MB QMI PSRAM (ARM) | 16 MB / **15.5 MB** | 520 KB SRAM + **8 MB PSRAM** / **256 MB VRAM** | SPI0 25 MHz, or 12 MHz if the test at the start fails |
| **`agy-shell-arm`** / **`agy-shell-riscv`** | Pico 2 ARM / RISC-V (interactive shell only, skips boot demos/tests) | 4 MB / **3.5 MB** | 520 KB SRAM / **32 MB VRAM** | SPI0 25 MHz, or 12 MHz if the test at the start fails |

> **Using a Waveshare RP2350-PiZero (8 MB PSRAM, SPI1 42 MHz, LED GP5)?**
> Use the dedicated sibling repository **`cortex-m33-pico2-smp-8.x`** (same branch `agy-tlb-smmu-symdb-8.x`), where 8 MB QMI PSRAM and Waveshare board pins are the default for both ARM and RISC-V.

## Wiring (Raspberry Pi Pico 2 / WeAct RP2350B)

- **SWD Debug & Flash Probe:** Raspberry Pi Debug Probe (CMSIS-DAP, VID:PID `2e8a:000c`) wired to SWDIO, SWCLK, GND.
- **UART0 Console (115200 8N1):** `GP0` (TX) and `GP1` (RX) connected to the Debug Probe UART or any 3.3 V USB-UART adapter.
- **Status LED:** `GP25`.
- **microSD Socket (SPI0):** `GP16` (MISO / RX), `GP17` (CS), `GP18` (SCK), `GP19` (MOSI / TX), 3.3 V, GND.

## Host Machine Prerequisites (Linux)

Install the basic host tools (Ubuntu/Debian example):

```sh
sudo apt update
sudo apt install -y git build-essential g++ make parted dosfstools picocom nodejs npm
npm install --global xpm
```

*(Optional, only needed if you want to regenerate PDF documentation from Markdown: install `pandoc` and `typst`.)*

---

# 3. Step 1 — Clone, Checkout & Install Toolchains

## 3.1 Clone and Select Branch `agy-tlb-smmu-symdb-8.x`

```sh
git clone https://github.com/dan-maio/smmu-pico2-smp-8.x.git mmu-pico2-smp-8.x
cd mmu-pico2-smp-8.x
git checkout agy-tlb-smmu-symdb-8.x
```

*(If cloning from a local mirror, replace the URL with `/home/dan/Downloads/GIT/mmu-pico2-smp-8.x.git`.)*

## 3.2 Install Pinned xPack Toolchains (`xpacks/.bin/`)

`xpm install` downloads the exact pinned ARM GCC (`arm-none-eabi-g++`), RISC-V GCC (`riscv-none-elf-g++`), CMake, Ninja, and OpenOCD binaries into `xpacks/.bin/`:

```sh
xpm install
```

Verify that the compilers and OpenOCD are present:

```sh
ls xpacks/.bin/arm-none-eabi-g++ xpacks/.bin/riscv-none-elf-g++ xpacks/.bin/openocd
```

## 3.3 Fetch Patch-Free External Dependencies (`build/xpacks`)

`agy-shlib/CMakeLists.txt` calls `./scripts/clone-deps.sh` automatically at configure time. You can also run it explicitly up front (recommended when checking network access or refreshing an older checkout):

```sh
./scripts/clone-deps.sh
```

> **Migrating from an older pre-`smp-8.1` workspace?**
> If you previously built this repo when `scripts/clone-deps.sh` applied local `tlb-smmu-local` patches, remove the stale clone once so you get the clean patch-free `smp-8.1` commits:
>
> ```sh
> rm -rf build/xpacks
> ./scripts/clone-deps.sh
> ```

---

# 4. Step 2 — Run the Host & Real ARM/RISC-V `ET_REL` Test Suite

Before touching hardware, run the full self-contained verification suite on your Linux host. It builds the example library and apps natively AND cross-compiles real ARM Cortex-M33 and RISC-V Hazard3 `ET_REL` binaries (`libdsp-*.lib`, `app_alpha-*.elf`, `app_beta-*.elf`, `app_gamma-*.elf`) and feeds them through the exact `agy::reloc`, `flash_store`, `sd_fat_cache`, and `mem_mgr` C++ engine:

```sh
make -C agy-shlib/tests test
```

## What You Will See (Expected Output)

1. **Native Linux C++ reciprocal virtual & multithreaded C++20 demos** (verifies the exact same C++20 source code compiles and executes cleanly with host `g++`):
   - `native_alpha` / `native_beta`: single `libdsp.so` + `AlphaFilter` (`avg=7.50`) / `BetaFilter` (`avg=-1.00`).
   - `native_mt_cpp` / `native_mt_cpp2`: multi-library `libcompute.so → libbroker.so` with `BoundedQueue<T, 16>`, `StatsReducer<float/int32_t>`, cross-library `broker::RangeError` exceptions + RTTI `dynamic_cast`, and concurrent worker threads (`mean=37.00` and `mean=135.00`).
2. **Simulated-Flash / Simulated-SD integration suite (`test_agy_loader`) — 1,844 assertions, 0 failures:**
   - **Test 1–5:** `mem_mgr` dynamic SRAM + 8 MB PSRAM extension, `sd_fat_cache` LRU cache, `flash_store` CRC-32 dual-copy persistence, and `sym_index` ODR weak/strong rules.
   - **Test 6 (Real ARM & RISC-V `ET_REL` — `libdsp` + 3 apps):** Loads `libdsp` **once** (`shlib_links=1`), links `app_alpha`, `app_beta`, and `app_gamma`, verifies Mode A/B veneers, `__agy_unresolved_trap`, Flash vtables, warm cache hit (`0` relinks), and ~98.5% SD cache hit rate.
   - **Test 7 (Real ARM & RISC-V `ET_REL` — Complex C++20 Multi-Lib + Templates + Exceptions + RTTI + µOS++ RTOS):** Loads `app_mt_cpp` and `app_mt_cpp2` concurrently, verifies **transitive lib-to-lib dependency resolution** (`libbroker` before `libcompute`, **0 veneers** between libs so RTTI `_ZTI*` resolves directly in Flash XIP!), verifies ARM `.ARM.exidx` AND zero-terminated RISC-V DWARF `.eh_frame` registration/unregistration, Mode A ↔ Mode B upgrade for `broker::app_validate_job`, and zero leaks.
   - **Test 8 (Interactive Shell CLI):** Verifies `help`, `ls [glob]`, `run <short-name>`, concurrent `demo` (Mode B per-ASID active), `ps`, `libs`, `mem`, `flash-clear` (active-app guard + full format), and microSD `rm <exact>`, `rm *.elf`, and `rm *`.
   - **Test 10 (Hardware-Hardening Regressions & Lib→App Data/RTTI):** Verifies automatic Flash cache invalidation across firmware rebuilds (`runtime_abi_id`), transitive relinking when an upstream `.lib` changes on microSD (with and without reboot), **Lib→App mutable variables (`app_var` + concurrent `app_var2` per-ASID isolation) and App RTTI (`app_rtti` / `_ZTI7AppBase`) on BOTH ARM and RISC-V**, warm-reboot persistence, a variable of three pages (`app_var_big`), clean `status::data_import` rejection of a variable that shares its section (`app_var_sec`), the same app three times at once, more than 20 `.lib` files on the card, and internal-SRAM-only NOR Flash programming buffers.
   - **Test 11 (the C++ library and the heap of each app):** 20,000 random steps on two app heaps, the order of static destructors, and `libcxx` linked **once** for two apps and another library, on ARM and RISC-V, with every entry of the RISC-V unwind tables checked and nothing left behind. Then four threads change the same atomic variables of 1, 2, 4 and 8 bytes, and the counters of `std::shared_ptr`.
   - **Test 12 (`app_stdcpp` in little memory):** the app of the stdc++ package links and loads in the SRAM that a board without PSRAM has.
   - **Test 13 (libraries that need each other):** a ring of three, on ARM and RISC-V: every address that one has of another (variables, type information, `inline` variables), two apps at once, a changed file, a restart, a copy missing from the flash or the card, a power loss at any moment of the link, little memory, and a small flash store.
   - **Test 14 (the sizes of the tables):** 32 libraries with 320 functions and 32 variables for one app, a ring of 16, names of 63 characters, 16 apps, 150 libraries and 150 apps one after the other, little memory, and the number of files that one start opens.
   - **Test 15 and 16 (libraries named in the arguments):** only those files are read, and three libraries that need each other give the same right result for all 16 ways to name them.
   - **Test 18 (`spawn` and shared memory):** the command line of `spawn`, `wait`, `kill`; segments in 2 KB and 512 KB, two apps and the system as users of one segment, a name that is removed while the segment is open, an app that ends without closing.
   - **Test 19 (`[pid app_name]`):** the mark in front of each line when several apps run: lines in pieces, long lines, and an app that ends in the middle of a line.
   - **Test 20 (the same name in two libraries):** the warning, the library in `( )` goes first, the app is linked again when the choice changes, an app that has the name too is refused, and three apps on one copy of `libkinds` and `libkinds2` with every kind of symbol.
   - **Import slots:** a change between Mode A and Mode B writes one word of each slot, on ARM and RISC-V.
   - **Persistent Mini-LSM `sym_db` Suite:** dual-ISA isolation (`SYMA_*` vs. `SYMR_*`), all defined non-local exports for `.lib` and `.elf`, posting-list priority (`LIB+GLOBAL > LIB+WEAK > APP+GLOBAL > APP+WEAK`), single-pass and 16-bucket compaction A/B flips, power-cut recovery, external PC sync, 30-line paged `symdb dump`, and cold-load benchmarks (`app_work`: **37 → 4** SD opens; `app_many`: **191 → 126** SD opens).

Look for the final summary line:

```text
  Agy-ShLib Test Suite: 1844 passed, 0 failed
```

## 4.2 Live ARM Cortex-M33 Hardware-Emulation Tests in QEMU (`qemu-test` & `qemu-shell`)

If `qemu-system-arm` is installed (`sudo apt install qemu-system-arm`), you can also execute the **actual relocated ARM Cortex-M33 `.lib` and `.elf` binaries live** on emulated Cortex-M33 silicon (`mps2-an505`) with a **real ARMv8-M MPU (`libtlb_smmu`)**, a **real 8 MB MBR + FAT32 + Swap SD disk image** (`fat32.cpp`), real Thumb-2 Mode A/B SRAM veneers, real ARM EHABI C++ exceptions unwinding across SRAM veneers, and real preemptive multi-threading — in **both SRAM-only (32 MB VRAM) and 8 MB PSRAM (256 MB VRAM + Tiered Swap) modes**:

```sh
make -C agy-shlib/tests qemu-test
```

Expected output:

```text
  QEMU ARM Cortex-M33 Live Suite (SRAM-only): 115 passed, 0 failed
  QEMU ARM Cortex-M33 Live Suite (8 MB PSRAM): 117 passed, 0 failed
```

To jump straight into the **interactive QEMU shell** without running the test suite:

```sh
make -C agy-shlib/tests qemu-shell        # SRAM-only (32 MB VRAM)
make -C agy-shlib/tests qemu-shell-psram  # 8 MB PSRAM (256 MB VRAM)
```

## 4.3 Optional On-Board Self-Test Firmware (`-DAGY_BOARD_TEST=ON`)

To embed all demo and regression modules directly inside the firmware image so the board auto-seeds the microSD card and runs the full hardware self-test suite on boot (reporting pass/fail over UART0 and SWD symbols `agy_bt_pass`/`agy_bt_fail`/`agy_bt_stack_left`):

```sh
cd agy-shlib
cmake --preset agy-arm -DAGY_BOARD_TEST=ON
cmake --build --preset agy-arm
```

It writes the example modules and the test modules to the main folder of the card (**files with the same names are replaced**) and removes the test modules at the end. It takes about one to two minutes. Flash `build/<preset>/agy-shlib-<arch>.elf` as in section 7.2; the last line on UART0 gives the result.

**What each test brings, which libraries and apps it has, and how they are built and used:** the tables in `cpp-agy.md`, section 12.

**Measured on 2 January 2027 (with persistent per-ISA `sym_db` + `spawn`/`shm` IPC):**

| Board | ISA | Result | Main stack never used (of 12,288 B) |
|---|---|---|---:|
| Pico 2 (SRAM-only, 2 KB Direct SHM) | ARM | **72 passed, 0 failed** (before the 12 newest checks) | **3,444 B** |
| Pico 2 (SRAM-only, 2 KB Direct SHM) | RISC-V | **71 passed, 0 failed** (before the 12 newest checks) | **3,120 B** |
| WeAct RP2350B (SRAM-only, 2 KB Direct SHM) | ARM | **84 passed, 0 failed** | **3,644 B** |
| WeAct RP2350B (SRAM-only, 2 KB Direct SHM) | RISC-V | **83 passed, 0 failed** | **3,072 B** |
| RP2350-PiZero (8 MB PSRAM, 512 KB Direct SHM) | ARM | **84 passed, 0 failed** | **3,644 B** |
| RP2350-PiZero (8 MB PSRAM, 512 KB Direct SHM) | RISC-V | **83 passed, 0 failed** | **3,072 B** |

On ARM there is one check more than on RISC-V (`LDREX`/`STREX` in virtual memory). After a restart there is one more if `app_alpha` is still in the Flash.

The image of this test is larger than 1 MB, so in this build only, the Flash store starts at `0x10180000` instead of `0x10080000`.

After a restart there is one more check if `app_alpha` is still in the Flash: it must start with nothing linked again. The test links so many modules that the oldest may have made room.

For the WeAct, use the preset `agy-weact-arm` on ARM. There is no WeAct preset for RISC-V; give the board to the Pico 2 one:

```sh
cmake --preset agy-riscv -B ../build/agy-weact-riscv -DBOARD_PROFILE=weact-rp2350 -DAGY_BOARD_TEST=ON
cmake --build ../build/agy-weact-riscv
```

---

# 5. Step 3 — Build RP2350 Firmware & SD-Card Modules

All CMake presets live in `agy-shlib/CMakePresets.json`. Enter `agy-shlib/` and configure + build the preset matching your board and CPU architecture:

## 5.1 Raspberry Pi Pico 2 — ARM Cortex-M33 (4 MB Flash, SRAM-only)

```sh
cd agy-shlib
cmake --preset agy-arm
cmake --build --preset agy-arm
```

## 5.2 Raspberry Pi Pico 2 — RISC-V Hazard3 (4 MB Flash, SRAM-only)

```sh
cd agy-shlib
cmake --preset agy-riscv
cmake --build --preset agy-riscv
```

## 5.3 WeAct RP2350B — ARM Cortex-M33 (16 MB Flash, 15.5 MB XIP Store)

```sh
cd agy-shlib
cmake --preset agy-weact-arm
cmake --build --preset agy-weact-arm
```

## 5.4 RP2350B + 8 MB QMI PSRAM — ARM Cortex-M33 (16 MB Flash, 256 MB VRAM)

```sh
cd agy-shlib
cmake --preset agy-psram-arm
cmake --build --preset agy-psram-arm
```

## 5.5 Interactive Shell Only (Skip Auto-Run Boot Demos & Tests)

To flash a firmware that mounts the microSD card, syncs `sym_db`, and immediately drops into the UART0 interactive shell (`agy-arm:/#` or `agy-riscv:/#`) without running auto-demos or board tests (sets `-DAGY_SHELL_ONLY=ON`):

```sh
cd agy-shlib
cmake --preset agy-shell-arm   && cmake --build --preset agy-shell-arm
cmake --preset agy-shell-riscv && cmake --build --preset agy-shell-riscv
```

## Build Artifacts & Measured Footprints

Each build produces **both** the bootable RP2350 firmware `.elf` **and** the SD-card `.lib` / `.elf` modules automatically:

| Preset | Firmware ELF | SD-Card Folder (`*.lib`, `*.elf`) | `.text` Size | Dynamic SRAM Arena |
|---|---|---|---:|---:|
| `agy-arm` | `build/agy-arm/agy-shlib-arm.elf` | `build/agy-arm/sdcard/` | 216,240 B | **256 KB** (64 frames) |
| `agy-riscv` | `build/agy-riscv/agy-shlib-riscv.elf` | `build/agy-riscv/sdcard/` | 258,648 B | **228 KB** (57 frames) |
| `agy-weact-arm` | `build/agy-weact-arm/agy-shlib-arm.elf` | `build/agy-weact-arm/sdcard/` | 216,240 B | **256 KB** (64 frames) |
| `agy-psram-arm` | `build/agy-psram-arm/agy-shlib-arm.elf` | `build/agy-psram-arm/sdcard/` | 217,312 B | **352 KB** (88 frames) + 8 MB PSRAM |

Each `sdcard/` directory contains **eleven** pure-relocation (`ET_REL`) files (where `<arch>` is `arm` or `riscv`):

- **Minimal `-fno-exceptions -fno-rtti` reciprocal virtual demo:**
  - `libdsp-<arch>.lib` — single-copy shared library (~2.8 KB) exporting `dsp::Pipeline` and importing `app::IHostService`
  - `app_alpha-<arch>.elf`, `app_beta-<arch>.elf`, `app_gamma-<arch>.elf` — three apps sharing `libdsp` (including subset-callback trap test)
- **Complex C++20 `-fexceptions -frtti` multi-library + templates + µOS++ SMP demo:**
  - `libbroker-<arch>.lib` — single-copy shared library exporting `std::exception` hierarchy (`BrokerError`, `RangeError`, `QueueClosedError`), explicit template `BoundedQueue<T, 16>` (protected by µOS++ `Mutex` + `CondVar` + `LockGuard`), and late-bound app callback `broker::app_validate_job` (which throws `RangeError` straight back through the Adaptive SRAM Veneer while `~LockGuard()` cleanly unlocks the mutex!)
  - `libcompute-<arch>.lib` — single-copy shared library **transitively depending on `libbroker`** (direct Flash XIP link, 0 veneers), exporting template `StatsReducer<T>`, virtual `IWorkerTask`, and multi-threaded µOS++ SMP `run_worker_pool()` (`Thread`, `Mutex`, `Semaphore`, cross-lib `dynamic_cast<const broker::RangeError*>`)
  - `app_mt_cpp-<arch>.elf` & `app_mt_cpp2-<arch>.elf` — two independent apps sharing the **same single Flash copies** of `libbroker` and `libcompute` with distinct policies (`STRICT-100` vs. `POSITIVE-500`) and concurrent µOS++ worker threads over `tlb_vmalloc` VRAM
- **Shared memory between apps:**
  - `app_prod-<arch>.elf` & `app_cons-<arch>.elf` — one app sends numbered messages to the other through a ring in the shared memory (`agy-spawn.md`, chapter 5)
- **The standard C++ library:**
  - `libcxx-<arch>.lib` — one copy for all apps and libraries that use `std::` (`cpp-agy.md`, section 5.5)

---

# 6. Step 4 — Format the microSD Card & Copy Modules

> **Warning:** Double-check your SD card block device with `lsblk` before formatting! Replace `/dev/sdX` with your actual card device (e.g. `/dev/sdb`), and use a USB card reader: the script does not work with names like `/dev/mmcblk0`.

From the repository root, run the included formatter script to create a 4 MiB-aligned **FAT32 Partition 1** (`RP2350DATA`) plus a **1 GiB raw swap Partition 2** (type `0x82`) for `libtlb_smmu`:

```sh
cd /path/to/mmu-pico2-smp-8.x
lsblk
sudo ./scripts/format-sdcard.sh /dev/sdX 1024
```

Mount Partition 1 and copy the built `.lib` and `.elf` modules to the root of the FAT32 filesystem (for an ARM build; substitute `agy-riscv` if flashing RISC-V, or copy both sets — filenames carry `-arm` / `-riscv` suffixes so they coexist cleanly on one card!):

```sh
sudo mkdir -p /mnt/rp2350sd
sudo mount /dev/sdX1 /mnt/rp2350sd

# Copy ARM modules (and/or RISC-V modules)
sudo cp build/agy-arm/sdcard/* /mnt/rp2350sd/
# sudo cp build/agy-riscv/sdcard/* /mnt/rp2350sd/

ls -la /mnt/rp2350sd/
sync
sudo umount /mnt/rp2350sd
```

Insert the microSD card into the board's SPI0 microSD slot.

---

# 7. Step 5 — Flash via OpenOCD & Run on Hardware

## 7.1 Open a Serial Terminal First (UART0, 115200 8N1)

Open a second terminal window so you see the full boot banner immediately after flashing:

```sh
picocom -b 115200 /dev/ttyACM0
```

*(Press `Ctrl-A` then `Ctrl-X` to exit `picocom`. Alternatively use `screen /dev/ttyACM0 115200`.)*

## 7.2 Flash Over SWD with `xpacks/.bin/openocd`

Run both commands from the **repository root**. Set `FLASHSIZE` to `0x400000` for a 4 MB Pico 2, or `0x1000000` for a 16 MB WeAct RP2350B / PSRAM board.

### Flashing ARM Firmware (`build/agy-arm/agy-shlib-arm.elf` on 4 MB Pico 2)

```sh
# 1. Rescue reset (clears any previous RISC-V or faulted state cleanly)
./xpacks/.bin/openocd \
  -f interface/cmsis-dap.cfg \
  -c "cmsis-dap vid_pid 0x2e8a 0x000c" \
  -c "adapter speed 2000" \
  -c "set FLASHSIZE 0x400000" \
  -c "set RESCUE 1" \
  -c "gdb port disabled" -c "telnet port disabled" -c "tcl port disabled" \
  -f target/rp2350.cfg \
  -c "init; shutdown"

# 2. Program, verify, and reset-run
./xpacks/.bin/openocd \
  -f interface/cmsis-dap.cfg \
  -c "cmsis-dap vid_pid 0x2e8a 0x000c" \
  -c "adapter speed 2000" \
  -c "set FLASHSIZE 0x400000" \
  -c "set USE_CORE { cm0 cm1 }" \
  -c "set USE_SMP 0" \
  -c "gdb port disabled" -c "telnet port disabled" -c "tcl port disabled" \
  -f target/rp2350.cfg \
  -c "init" \
  -c "targets rp2350.cm0; halt; mww 0x40120158 0; mww 0x40018004 0x01000000; mww 0x40018004 0; rp2350.cm1 arp_examine" \
  -c "reset init" \
  -c "program build/agy-arm/agy-shlib-arm.elf verify" \
  -c "reset run" \
  -c "shutdown"
```

### Flashing RISC-V Firmware (`build/agy-riscv/agy-shlib-riscv.elf`)

Use the **exact same two commands**, changing only the `program` path to `build/agy-riscv/agy-shlib-riscv.elf` (the RP2350 bootrom reads the embedded `IMAGE_DEF` block and switches the cores to Hazard3 automatically on reset).

> **Note for RISC-V:** Right after `reset run`, the RP2350 switches from ARM Cortex-M33 to RISC-V Hazard3, so OpenOCD loses the `cm0` DAP and may print a warning / exit code `1`. As long as OpenOCD printed **`** Verified OK **`** right before `reset run`, flashing succeeded and the RISC-V firmware is already running on UART0!

*(For 16 MB WeAct RP2350B or `agy-psram-arm`, replace `0x400000` with `0x1000000` and point `program` to `build/agy-weact-arm/agy-shlib-arm.elf` or `build/agy-psram-arm/agy-shlib-arm.elf`.)*

## 7.3 What Happens on Boot (UART0 Output Walkthrough)

Immediately after `reset run`, `agy-shlib/core/main.cpp` performs these steps and prints live telemetry on UART0:

1. **Dynamic memory & `libtlb_smmu` init:** Claims all free internal SRAM (`__agy_arena_start`..`__agy_arena_end`, 256 KB on ARM / 228 KB on RISC-V) as elastic 4 KB TLB frames, activates Core 1 SMP, and initializes raw SD Partition 2 swap.
2. **FAT32 mount & Flash XIP store recovery:** Mounts Partition 1 and validates the dual-copy Flash store superblock (`0x10080000`).
3. **Cold link & run of `app_alpha`:** Sees `app_alpha` needs `libdsp`. Links `libdsp` **once** into Flash XIP (`FK_SHLIB`), links `app_alpha` (`FK_APP`), patches `libdsp`'s SRAM import veneers to `AlphaHost`, and runs the reciprocal C++ virtual pipeline (`avg=7.50`).
4. **Cold link & run of `app_beta`:** **Reuses the exact same Flash copy of `libdsp`** (`shlib_links` stays `1`, `shlib_cache_hits` increments!), links only `app_beta`, re-points the SRAM veneers in nanoseconds (0 Flash writes for `libdsp`!), and runs `BetaFilter` / `BetaHost` (`avg=-1.00`).
5. **Cold link & run of `app_gamma`:** Again reuses the single Flash copy of `libdsp`; unbound callbacks stay safely guarded by `__agy_unresolved_trap`.
6. **Second run of `app_alpha` (`WARM CACHE HIT`):** Both `libdsp` and `app_alpha` are already in the persistent Flash store — **zero relinks, zero Flash writes** (the files are read once to check their CRC-32). Power-cycle the board and even the very first launch after reboot will be a warm Flash hit!

7. **`app_mt_cpp` and `app_mt_cpp2`:** the larger C++ example with two libraries, exceptions and threads, if its files are on the card.

Sample status block on UART0 (Pico 2 ARM, first boot on a fresh Flash store, a card with only `libdsp` and its three apps; with all eleven files it counts 3 shared libraries and 5 apps):

```text
=== Agy-ShLib Status ===
  SRAM arena: 256 KB total, ... KB used, .../64 pages lent (TLB floor 16)
  Ext PSRAM : none (SRAM-only) (heap 0 KB, L2 0 KB, ipc 0 KB, swap 0 KB)
  Direct SHM: 2 KB (SRAM @ 0x20......, 0 B used, 0 segs)
  Flash XIP : 3584 KB store, 36 KB used, 1 shlibs (1-copy), 3 apps
  Loader    : shlib links=1 hits=3 | app links=3 hits=1 | veneers=3 (A=3 B=0)
```

Notice the key numbers: **`1 shlibs (1-copy)`**, **`shlib links=1 hits=3`** (linked once, shared across all four app launches!).

## 7.4 Interactive UART0 Shell (`agy-arm:/# ` / `agy-riscv:/# `)

After the boot self-check completes, the firmware drops straight into an interactive **UART0 CLI shell** (with line editing, `Ctrl-C`, `Ctrl-L`, and Up/Down command history):

| Command | Description |
|---|---|
| `ls [pattern]` | List files on microSD FAT32 Partition 1 (supports `*` and `?` globs, e.g., `ls *.lib`) |
| `rm <name \| pattern>` | Delete file(s) from microSD FAT32: exact filename (`rm app_gamma-arm.elf`), glob (`rm *.elf`), or wildcard all (`rm *`), also pruning stale idle Flash cache entries |
| `run <app> [p1 ...] [(lib1, ...)]` | Load and run an app (short names auto-resolve to `-arm.elf` / `-riscv.elf`, e.g., `run app_alpha` or `run app_work p1 p2 (libwork)`). Parameters `p1 ... pn` go strictly to `main(argc, argv)`; shared libraries inside `(...)` (comma- or space-separated) are searched first. You can also omit `run` and type `<app> [p1 ...] [(lib1, ...)]` directly when `<app>` is on the SD card |
| `spawn [-w] <a1> [a2 ...] \| <a1> [p1...] [(l1,...)] ; <a2> ...` | Launch 1..16 apps concurrently in background (`-w`/`--wait`: wait synchronously) with full per-app `main()` params and `(libs)` (e.g., `spawn app_prod --count 64 ; app_cons --count 64 --unlink` or `spawn app_alpha (libdsp) app_beta (libdsp)`) |
| `wait [pid \| all]` | Wait for background spawned job(s) to finish and print exit status. `Ctrl-C` ends the waiting, not the jobs |
| `kill <pid \| name \| all>` | Cooperatively stop running background job(s) via `agy_should_stop()` |
| `shm [rm <name> \| clear]` | Inspect Direct Shared RAM (**2 KB** SRAM / **512 KB** PSRAM) and Virtual TLB SHM (1 MB VRAM), unlink a named segment, or all of them. The memory of a segment that is still open is free when the last app closes it |
| `run -p ...`, `spawn -p ...`, `demo -p ...` | The same commands, and print after the load the addresses of each app and library (code, virtual and real data) and the caches used (`README.md`, section 9.4) |
| `demo [app1 app2]` | Concurrent SMP multi-app demo (defaults to `app_alpha` + `app_beta`; try `demo app_mt_cpp app_mt_cpp2`) proving single-copy `.lib` sharing and live **Mode A → Mode B → Mode A** SRAM veneers |
| `ps` | Show active & background jobs (`PID`, `ASID`, `STATE`, `LIBS`, `CODE_XIP`, `NAME`) |
| `libs` | Inspect all single-copy Flash XIP shared libraries (`refcount`, CoW VA) and every Adaptive SRAM Import Veneer slot (`ModeA(12ns)` vs. `ModeB(ASID)`) |
| `mem` (or `status`) | Print full SRAM arena, PSRAM, tiered swap, Flash XIP store, and loader telemetry |
| `symdb [status\|dump\|find <sym>\|sync [--crc]\|compact\|rebuild]` | Inspect and maintain the persistent per-ISA microSD symbol database (`SYMA_*` on ARM, `SYMR_*` on RISC-V). `symdb dump` (aliases `list`, `show`) displays all indexed modules and every exported symbol with its provider list (`name[LGF]`: library or app, `GLOBAL` or `WEAK`, function, object or `?`), **pausing every 30 lines** (`Enter`/`Space` to continue, `q` to quit) |
| `flash-clear` | Format the persistent Flash XIP store and reset the loader cache (safely refused while apps are active) |
| `clear` / `help` | Clear screen or show command summary |

---

# 8. Step 6 — Write & Compile Your Own `.lib` and `.elf`

You can build your own shared libraries and applications without modifying the firmware at all — compile shared libraries with `agy-shlib/ld/agy_et_rel.ld`, compile `.elf` apps with `-fdata-sections -T agy-shlib/ld/agy_app_rel.ld`, and drop them onto the microSD card!

## 8.1 C++ Rules to Keep in Mind

1. **Minimal vs. Full C++20 flags:** Use `-fno-pic -r -nostdlib -std=gnu++20`, and `-ffreestanding` for small modules that do not use the standard C++ library (rule 9). For minimal footprint add `-fno-exceptions -fno-rtti -fno-threadsafe-statics`; for **C++ exceptions, RTTI (`dynamic_cast`), and templates** across `.lib` ↔ `.elf` boundaries use **`-fexceptions -frtti`** (and on RISC-V omit `-fno-unwind-tables` so GCC emits `.eh_frame`, which `agy::reloc` zero-terminates and registers automatically).
2. **µOS++ IIIe SMP threads & sync:** Include `agy-shlib/examples/agy_rtos.hpp` (`agy::rtos::Thread`, `Mutex`, `LockGuard<M>`, `CondVar`, `Semaphore`) — worker threads spawned by an app automatically inherit its `tlb-smmu` address space (CoW globals + VRAM) and get their own per-thread `__cxa_get_globals` exception slot.
3. **Give every virtual class (including custom `std::exception` subclasses) an out-of-line key function** (e.g., define its virtual destructor in its `.cpp` file) so GCC emits one strong vtable and `_ZTI*` RTTI record in `.rodata`.
4. **Apps link with `agy-shlib/examples/crt0_agy.c`** (runs `.init_array`, `main(argc, argv)`, `.fini_array`). Libraries omit `crt0_agy.c`; `agy::reloc` invokes their `.init_array` in topological dependency order (`libbroker` before `libcompute`).
5. **Extended virtual memory:** Any app or library can call `agy_vmalloc(size)` / `agy_vfree(ptr)` (declared in `agy-shlib/examples/agy_rt.h`) to allocate megabytes of virtual data in the `libtlb_smmu` window (32 MB on Pico 2, 256 MB with PSRAM).
6. **Lib → App variables & App RTTI (`extern int app_var;`, `_ZTI*`):** Supported natively via per-ASID `tlb-smmu` data pages (up to 128 variables in total, 32 per app, and 256 pages of 4 KB for all together) when the app is built with `-fdata-sections -T agy-shlib/ld/agy_app_rel.ld` (default for all `.elf` apps). Two concurrent apps sharing one `.lib` stay fully isolated at the same virtual address. Apps built without `-fdata-sections` are still refused cleanly with `data_import` and the symbol's name. For hot values, a getter function or library-owned base class is still faster than a ~2 µs virtual-memory trap.
7. **File names:** up to 63 characters, ending in `-arm.lib` / `-riscv.lib` for libraries. The loader looks at all libraries of its ISA on the card, each file once. **To separate execution parameters for `main()` from shared libraries, put libraries inside parentheses `(...)`:** `run app_work p1 p2 (libwork)` (or without parameters: `run app_work (libwork)`, or directly `app_work p1 p2 (libwork)` / `app_pair (libpair_a, libpair_b)`), any number, in any order. Named libraries are searched first; other files only if something is missing, and `'...' was not named, found on the card` tells which one was forgotten (`cpp-agy.md`, section 5.8). If several libraries have the same name, the named one is used, and without a name the loader takes one and prints a warning (section 13.7).
8. **Only the functions that somebody gives:** a module can use what is in the `AGY_EXP` list of `agy-shlib/core/cpp_runtime.cpp`, in `agy-shlib/libcxx/symbols.txt`, and what other modules export. If an app needs another function, the loader refuses it (`symbol_not_found`, with the name). If a library does, the app starts, and stops with `called unbound external app symbol veneer` when the function is called.
9. **The standard C++ library** (`std::vector`, `std::string`, `std::map`, `std::function`, `std::thread`, `std::mutex`, `std::async`, `thread_local`, ...) works with `libcxx-arm.lib` / `libcxx-riscv.lib` on the card. The build makes it in `sdcard/`. Compile with `-fexceptions -frtti -fno-builtin-printf` and without `-ffreestanding`. There is one copy for all apps, and each app has its own heap. Not there: `<iostream>`, `<sstream>`, `std::format`, and a date (the clocks count from the start of the board) (full list: `cpp-agy.md`, section 5.5). **Add `-isystem agy-shlib/libcxx/include`:** it gives `std::thread` and `std::mutex`, and makes `std::shared_ptr` safe between threads, and all modules that hand one to each other must be built with it. On RISC-V do not add `-Wl,--gc-sections` to a module with exceptions: with `-r` the GNU linker damages the unwind table, and the first exception ends in a trap.
10. **Small stacks:** 8 KB for an app, 6 KB for an `agy::rtos::Thread` unless it asks for more. Put big data in `agy_vmalloc()`.

11. **`std::atomic`** works between threads on both cores, in apps and libraries: 1, 2 and 4 bytes with the processor's instructions, 8 bytes and more with a mutex in the firmware (never in an interrupt). In a library each access is a trap, so it is slow. Memory in the PSRAM is not safe for it: use a global variable or the stack.

12. **Libraries may need each other** (up to 16 in a ring): functions, variables, classes and exceptions work in all directions. Do not use an object of another library of the ring in the constructor of a global object. If one file changes, all of them are linked again.

**How to write and build each kind of symbol** (functions, variables, classes, virtual functions, types, exceptions, templates), for both directions: `cpp-agy.md`, section 13. The reasons for the limits are in its section 5.

## 8.2 Exact Standalone Compile Commands

These are for small modules without the standard C++ library. For a module that uses it (rule 9), replace `-ffreestanding` with `-fno-builtin-printf -isystem agy-shlib/libcxx/include`, and replace `-fno-exceptions -fno-rtti -fno-threadsafe-statics` with `-fexceptions -frtti`. On RISC-V also leave out `-fno-asynchronous-unwind-tables -fno-unwind-tables`.

### ARM Cortex-M33 (`.lib` and `.elf`)

```sh
# Build a single-copy shared library: mylib-arm.lib
./xpacks/.bin/arm-none-eabi-g++ \
  -mcpu=cortex-m33 -mthumb -mfloat-abi=hard -mfpu=fpv5-sp-d16 -mlong-calls \
  -Os -ffreestanding -nostdlib -fno-pic -std=gnu++20 \
  -fno-exceptions -fno-rtti -fno-threadsafe-statics \
  -r -Wl,--force-group-allocation -T agy-shlib/ld/agy_et_rel.ld \
  -I agy-shlib/examples \
  mylib.cpp -o mylib-arm.lib.full
./xpacks/.bin/arm-none-eabi-objcopy --strip-unneeded -R .comment -R .ARM.attributes \
  mylib-arm.lib.full mylib-arm.lib

# Build an application: myapp-arm.elf
./xpacks/.bin/arm-none-eabi-g++ \
  -mcpu=cortex-m33 -mthumb -mfloat-abi=hard -mfpu=fpv5-sp-d16 -mlong-calls \
  -Os -ffreestanding -nostdlib -fno-pic -fdata-sections -std=gnu++20 \
  -fno-exceptions -fno-rtti -fno-threadsafe-statics \
  -r -Wl,--force-group-allocation -T agy-shlib/ld/agy_app_rel.ld \
  -I agy-shlib/examples \
  -x c++ agy-shlib/examples/crt0_agy.c myapp.cpp -o myapp-arm.elf.full
./xpacks/.bin/arm-none-eabi-objcopy --strip-unneeded -R .comment -R .ARM.attributes \
  myapp-arm.elf.full myapp-arm.elf
```

### RISC-V Hazard3 (`.lib` and `.elf`)

```sh
# Build a single-copy shared library: mylib-riscv.lib
./xpacks/.bin/riscv-none-elf-g++ \
  -march=rv32imc_zicsr_zifencei_zba_zbb_zbs -mabi=ilp32 \
  -mcmodel=medany -mno-relax -msmall-data-limit=0 \
  -fno-asynchronous-unwind-tables -fno-unwind-tables \
  -Os -ffreestanding -nostdlib -fno-pic -std=gnu++20 \
  -fno-exceptions -fno-rtti -fno-threadsafe-statics \
  -r -Wl,--force-group-allocation -T agy-shlib/ld/agy_et_rel.ld \
  -I agy-shlib/examples \
  mylib.cpp -o mylib-riscv.lib.full
./xpacks/.bin/riscv-none-elf-objcopy --strip-unneeded -R .comment -R .riscv.attributes \
  mylib-riscv.lib.full mylib-riscv.lib
```

*(For a RISC-V `.elf` app, add `-fdata-sections`, use `-T agy-shlib/ld/agy_app_rel.ld`, and add `-x c++ agy-shlib/examples/crt0_agy.c` before `myapp.cpp`, just like ARM.)*

---

# 9. Without PSRAM vs. With 8 MB PSRAM at a Glance

The exact same `Agy-ShLib` source architecture runs on both base Pico 2 boards (SRAM-only) and 8 MB QMI PSRAM boards (e.g., Waveshare RP2350-PiZero in sibling repo `cortex-m33-pico2-smp-8.x`, or `agy-psram-arm` here):

| Capability | Without PSRAM (`agy-arm` / `agy-riscv`) | With 8 MB QMI PSRAM (`cortex-m33-pico2-smp-8.x` / `agy-psram-arm`) |
|---|---|---|
| **Virtual memory window (`libtlb_smmu`)** | **32 MB** (`0x60000000`–`0x61FFFFFF`) | **256 MB** (`0x60000000`–`0x6FFFFFFF`) |
| **Free dynamic internal SRAM arena** | **256 KB** ARM / **228 KB** RISC-V | **384 KB** ARM / **356 KB** RISC-V (+128 KB freed!) |
| **L2 page tables & swap bitmap** | Internal SRAM (96 KB + 32 KB) | PSRAM (`0x11000000` 512 KB + `0x117F8000` 32 KB) |
| **Tier 1 dynamic pool (linker/cache/spill)** | Internal SRAM (8-sector / 4 KB FAT LRU) | **1 MB PSRAM** (`0x11080000`, 16-sector / 8 KB FAT LRU) |
| **Swap backend & latency** | Direct microSD Partition 2 (~1.2–2.0 ms) | **~5.97 MB (`6,112 KB`) PSRAM DMA Tier-1 (~130 µs)** → 1 GB SD Tier-2 (with **512 KB** Direct IPC SHM at `0x11180000`) |
| **Shared-library fixed VA window** | `0x61B00000`–`0x61EFFFFF` (4 MB) | `0x6F000000`–`0x6FEFFFFF` (**15 MB**) |
| **Single-copy `.lib` & C++ virtuals** | Identical (zero app code changes!) | Identical (zero app code changes!) |

---

# 10. Documentation Map & Troubleshooting

## Related Documents in This Repository

- **`agy-sym-db.md` / `agy-sym-db.pdf`** — Complete design, binary format, per-ISA isolation (`SYMA_*`/`SYMR_*`), compaction strategy, and benchmarks for the persistent microSD exported symbol database (`agy::symdb::sym_db`).
- **`agy-shared-lib.md` / `agy-shared-lib.pdf`** — Full architectural specification, diagrams (`docs/figures/agy_shared_lib/01..05*.svg`), and deep analysis of `libtlb_smmu`, `agy::reloc`, Adaptive SRAM Veneers, and 5-layer caching.
- **`cpp-agy.md` / `cpp-agy.pdf`** — How to write a new C++ test, step by step, why the limits for modules exist, and the tables of all tests (section 12).
- **`agy-shlib/README.md` / `README.pdf`** — The full guide from cloning to running: PC, QEMU, SD card, board; the shell only, all tests, or one chosen test; every shell command with examples.
- **`aby-summary.md` / `aby-summary.pdf`** — Plain-English explanation of why, how and how to use it, with and without PSRAM, and the board results.
- **Sibling PSRAM repository (`cortex-m33-pico2-smp-8.x`):** the same documents for the RP2350-PiZero.

## Regenerating This PDF

```sh
pandoc agy-shlib/docs/readme-agy-shared.md -o agy-shlib/docs/readme-agy-shared.pdf --from=markdown \
  --pdf-engine=typst --template=docs/pdf-style.typ --toc --toc-depth=2 --resource-path="agy-shlib/docs:."
```

## Quick Troubleshooting

- **CMake error: `Expected xPack toolchain in .../xpacks/.bin`:** Always configure via presets (`cd agy-shlib && cmake --preset agy-arm`), and make sure you ran `xpm install` in the repo root first.
- **CMake error during `scripts/clone-deps.sh`:** Check network access, or if you had an older pre-`smp-8.1` `build/xpacks`, delete `build/xpacks` and re-run `./scripts/clone-deps.sh`.
- **`warning: no FAT32 card detected` on UART0:** Verify SPI0 wiring (`GP16`–`GP19`), 3.3 V power, and that Partition 1 was formatted with `scripts/format-sdcard.sh`.
- **`symdb status` says `NOT COMPLETE`:** the card is full or could not be read. Apps still start, more slowly. Make room on the card, then `symdb sync`.
- **`agy_shm_open` gives no memory:** `shm` shows what is in use. A segment with `(removed, still open)` goes when its last app ends. Without PSRAM there are only 2 KB for all.
- **OpenOCD cannot attach to a stuck board:** Always run Step 1 (`set RESCUE 1`) before Step 2 (`program ... verify`).
- **`load '...' failed: data_import <symbol>`:** the app was built without `-fdata-sections -T agy-shlib/ld/agy_app_rel.ld`, or another app uses the library, which would have to be linked again for a larger variable (see rule 6 in section 8.1).
- **`load '...' failed: symbol_not_found`:** the `.lib` that has the symbol is not on the card, its name is longer than 63 characters, or the app uses a function that nobody gives (rule 8 in section 8.1). The loader prints the name. If it is a function of the standard library, add it to `agy-shlib/libcxx/symbols.txt`.
- **`called unbound external app symbol veneer`:** a library called a function that neither the app nor the firmware has.
- **`This header is not available in freestanding mode`:** leave `-ffreestanding` out, and put `libcxx` on the card: see rule 9 in section 8.1.
