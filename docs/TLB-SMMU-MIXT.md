---
title: "RP2350-UnixMixt: One OS, Two Roots (ARM or RISC-V)"
subtitle: "A plain-English guide to the ARM root, the RISC-V root, building, flashing, OpenOCD, and writing apps for the virtual environment"
date: "22 December 2026"
---

> **Board profiles note:** This tree builds two no-PSRAM profiles from the same source and the selected JSON: **`pico2`** (default; standard Raspberry Pi Pico 2, RP2350A, 520 KB SRAM, 4 MB QSPI Flash, UART0 GPIO0/1, LED GPIO25, `os_config.json`) and **`weact-rp2350`** (WeAct RP2350B, 520 KB SRAM, 16 MB QSPI Flash, UART0 GPIO0/1, LED GPIO25, `os_config-weact-rp2350.json`). Both use microSD on **SPI0 GPIO16-19 (12 MHz)**; PSRAM-dependent features (PSRAM app area, PSRAM fast swap tier, PSRAM heap, PSRAM library windows) are **disabled** by `PICO2_NO_PSRAM=1`. Both profiles enable the **streamed flash app cache** (SCL patch 0007; code/exports in flash XIP, globals in the 24 KB SRAM cache-globals region) and the **FK_LIBFILE `.lib` cache**; `weact-rp2350` also enables **flash data files** (`flash put`, `sys_flash_map`/`mmap`) in its 12 MB app store at `0x10400000`, while `pico2` keeps data files disabled and uses its 1 MB app store at `0x10300000` for app/unit/libfile entries. Both have a **32 MB VRAM window** with **48 SRAM 2 KB page tables (96 KB)**, SHM at `0x61F00000` (1 MB) and the 4 MB fixed shared-library data window at `0x61B00000`–`0x61EFFFFF`. Both share one SRAM arena between TLB frames and the process pool with a 64 KB TLB floor (`frames_min_kb=64`). Unless stated otherwise, numbers below are the `pico2` profile: `max_procs = 3`, defaults 8 KB main stack / 4 KB heap / 2 KB thread stack, SRAM configured pools 160 KB ARM / 128 KB RISC-V, TLB/pool arena 224 KB ARM / 192 KB RISC-V (56 / 48 × 4 KB frames when the pool is empty), 64 seeded files (`APPS=all`; `--all` adds `bigcpp` and its libraries, `guard` and `files`: 76). The `weact-rp2350` profile has `max_procs = 5`, defaults 12/6/3 KB, `uos_threads_per_proc = 2`, SRAM configured pools 160 KB ARM / 128 KB RISC-V, TLB/pool arena 224 KB ARM / 192 KB RISC-V (56 / 48 × 4 KB frames when the pool is empty), 16 MB Flash, and a 12 MB app store at `0x10400000`; 64 seeded files (`APPS=all`; `--all` adds `bigcpp` and its libraries, `guard` and `files`: 76). Default 64-seed image ends (measured before 25 December 2026): `pico2` ARM `0x100fd9d0`, RISC-V `0x101106b8`; `weact-rp2350` ARM `0x100fe4d0`, RISC-V `0x10111228`; the `--all` (76-seeded-file) build ends at `0x1013b4c8` (pico2 ARM) / `0x1014daf0` (pico2 RISC-V); `rv_sup_xip` is in a 64 KB slot at `0x102F0000`. See [`README-PICO2.md`](../README-PICO2.md) for the full profile summary. Build with `cmake --preset weact-arm` / `weact-riscv` or `./shell.sh --board weact-rp2350 --root arm|riscv`.


*Branch `code-in-flash` (22 December 2026): code and libraries run only from flash (XIP); app and `.lib` files stay on the SD card until `exec` links them into the flash app store; big data goes to VMEM. The earlier code-VMEM paging, overlays and RAM code loader were removed (`docs/big_code_and_data.md`). Dynamic process admission is implemented up to `MAX_PROC_SLOTS = 16`; `max_procs` caps it (3 on `pico2`, 5 on WeAct).*

*This copy belongs to `micro-os-tlb-smmu-elf-opt`: paths are relative to that folder, and the OS is built with CMake on µOS++ IIIe SMP, fetched by `scripts/clone-deps.sh` (Section 6.1).*

# 1. What This Is, in One Page

The Raspberry Pi **RP2350** chip has a rare feature: each of its two
processor "sockets" contains **two different CPUs**, an **Arm Cortex-M33**
and a **Hazard3 RISC-V** core. At reset, a register called `ARCHSEL` chooses
which of the two each socket runs. Only one CPU per socket runs at a time,
but you can mix them: socket 0 can be Arm while socket 1 is RISC-V.

**RP2350-UnixMixt** is a tiny Unix-like operating system that uses this
feature fully. It runs on the **Raspberry Pi Pico 2 (RP2350A)** board
(520 KB SRAM, 4 MB QSPI Flash, no PSRAM, external microSD on SPI0 GPIO16-19)
at **250 MHz**, and it can boot in two ways:

- **ARM root:** both cores run the OS as **Arm Cortex-M33**. Arm apps run
  directly. When you start a RISC-V app, the OS switches **Core 1** to
  **Hazard3 RISC-V** on the fly, runs the RISC-V app there, and switches
  Core 1 back to Arm when the last RISC-V app ends.
- **RISC-V root:** both cores run the OS as **Hazard3 RISC-V**. RISC-V apps
  run directly. When you start an Arm app, the OS switches **Core 1** to
  **Cortex-M33**, runs the Arm app there, and switches Core 1 back to RISC-V
  when the last Arm app ends.

It is **the same OS** in both cases: the same source file
(`tests/rp2350-unix-lite/main.cpp`), the same shell (prompt
`rp2350-arm:/# ` on the ARM root, `rp2350-riscv:/# ` on the RISC-V root, so
you always see which root you are talking to), the same commands, the same
apps (Section 6.2.1), the same split-screen terminal tool, and the same lean
boot. Only a handful of lines differ, selected automatically by the compiler
(Section 4).

You pick the root when you start it:

```sh
cd /home/dan/Downloads/PICO2/mmu-pico2
xpm install                # once: compilers + OpenOCD (Section 6.1)
scripts/clone-deps.sh      # once: fetch µOS++ (Section 6.1)
./shell.sh --root arm      # build, flash and talk to the ARM root
./shell.sh --root riscv    # build, flash and talk to the RISC-V root
```

What every app gets, whichever ISA it is written for and whichever root is
running:

- its own private **27 MB virtual address space** at `0x60000000` (plus the
  4 MB fixed shared-library data window at `0x61B00000`–`0x61EFFFFF`), backed
  by the shared SRAM arena frames (TLB floor 64 KB / 16 frames; 56/48
  Pico 2 ARM/RV, 56/48 WeAct ARM/RV frames when the pool is empty) and
  **1 GB of cold swap on the microSD card** (SPI0 @ 12 MHz; there is no
  PSRAM fast tier), provided by the software MMU library `libtlb_smmu`;
- **1 MB of shared memory** at `0x61F00000` for talking to other apps, even
  apps of the other ISA;
- files on the **FAT32** partition of the SD card;
- its own **terminal window** when it prints, and keyboard input;
- a 30-entry **system-call table** (`unix_abi.h`), identical on both ISAs.

# 2. The Hardware and the Words Used Here

## 2.1 The board and the cables

| Part | What it is | Why it matters |
|---|---|---|
| Raspberry Pi Pico 2 (RP2350A) | RP2350A (2 sockets × {Cortex-M33, Hazard3}), 520 KB SRAM, 4 MB flash, no PSRAM | The target |
| microSD card (SPI0 adapter) | MBR partition 1 = **FAT32** (apps and files); partition 2 = **1 GB raw swap** (optional) | Apps live on partition 1; virtual memory pages out to partition 2; pins GPIO16 MISO, GPIO17 CS, GPIO18 SCK, GPIO19 MOSI |
| CMSIS-DAP probe (Raspberry Pi Debug Probe `2e8a:000c`, the one `shell.sh` uses) | SWD debug probe **and** a USB serial bridge | OpenOCD flashes through it; **`/dev/ttyACMx` is its serial bridge**, wired to the board's UART0 (GPIO0 TX, GPIO1 RX, 115200 8N1) |
| GPIO25 LED | Lights only while the SD card is being read or written | A quick visual "swap is working" signal |

**Important:** `/dev/ttyACM0` (or `/dev/ttyACM1` after replug; `shell.sh`
auto-detects it via `/dev/serial/by-id/*Raspberry_Pi_Debug_Probe*`) belongs to the probe. While
OpenOCD keeps the probe busy (for example during `run.sh`, Section 6.3), a
terminal on `/dev/ttyACMx` shows nothing, although the board is printing.
`shell.sh` releases the probe after flashing, and `term.py`/`mux.py`/`xfer.py`
reset the probe's internal UART ring buffer automatically on open (Section 6.5.8).

## 2.2 Words used in this document

| Word | Meaning |
|---|---|
| **Root** | The ISA the OS kernel runs on, on **both** cores, most of the time |
| **Native app** | An app built for the root's ISA. It runs as normal OS threads, on either core |
| **Guest app** | An app built for the other ISA. It runs only on Core 1, after Core 1 has been switched |
| **Guest supervisor** | A small program (≈5.5 KB on ARM root for RISC-V guests; 20 KB slot for `arm_sup` on the RISC-V root) that the OS loads onto Core 1 when Core 1 switches ISA. It runs guest apps and forwards their system calls to the OS on Core 0 |
| **`ARCHSEL`** | The register (`0x40120158`) that chooses the ISA of each socket at its next reset. Bit 0 = Core 0, bit 1 = Core 1; `0` = Arm, `1` = RISC-V. `ARCHSEL_STATUS` (`0x4012015C`) shows what is running now |
| **µOS++ IIIe SMP** | The real-time kernel. "SMP" means one shared list of ready threads, served by both cores |
| **Unpinned** | A thread may run on any core (`AFF=0+1` in `ps`). In this OS **no thread is ever pinned** |
| **Offline core** | A core the scheduler has taken out of service; it runs only its idle thread (Section 5.2) |
| **ASID** | Address-space number. Every process has its own, so two apps can both use `0x60000000` without seeing each other |
| **VRAM** | The virtual window `0x60000000`–`0x61FFFFFF` managed by `libtlb_smmu` |

# 3. The Two Roots Side by Side

| | **ARM root** | **RISC-V root** |
|---|---|---|
| Kernel cores | 2 × Arm Cortex-M33 | 2 × Hazard3 RV32IMAC |
| Kernel | µOS++ IIIe SMP + `micro-os-plus-iii-cortexm` RP2350 port (kernel `cortexm-pico2` board files) | µOS++ IIIe SMP + `micro-os-plus-iii-riscv` port (kernel `riscv-pico2` board files) |
| Kernel code runs from | XIP flash (4 MB at `0x10000000`); hot MMU code in SRAM | XIP flash (4 MB at `0x10000000`); hot MMU code in SRAM |
| MMU library | `libtlb_smmu` for Arm (MPU trap window) | `libtlb_smmu` for RISC-V (PMP trap window) |
| `ARCHSEL` normally | `0x0` (Arm + Arm) | `0x3` (RISC-V + RISC-V) |
| `ARCHSEL` with a guest app running | `0x2` (Core 1 = RISC-V) | `0x1` (Core 1 = Arm) |
| Native apps | ARM `.elf` (`*-arm.elf`, `e_machine` 40) | RISC-V `.elf` (`*-riscv.elf`, `e_machine` 243) |
| Guest apps | RISC-V `.elf` (`*-riscv.elf`) | ARM `.elf` (`*-arm.elf`) |
| Guest supervisor | `rv_sup.bin` (6,140 B in the current build) at `0x2007C000`, and `rv_sup_xip.bin` (38,320 B) in flash at `0x102F0000` (the C/C++ runtime of RISC-V guests) | `arm_sup.bin` (~20 KB: 20,224 B `pico2`, 20,228 B WeAct in the current build, with the C++ runtime of ARM guests) at `0x2007A000` (20 KB slot) |
| Wake-up between cores (IPI) | SIO FIFO interrupt | CLINT `msip` software interrupt |
| Shell prompt | `rp2350-arm:/# ` | `rp2350-riscv:/# ` |
| Banner line | `RP2350-UnixLite Pico 2 -- ARM ROOT (2x ARM Cortex-M33, 250 MHz, no PSRAM)` | `RP2350-UnixLite Pico 2 -- RISC-V ROOT (2x Hazard3 RV32, 250 MHz, no PSRAM)` |
| CMake preset → build folder | `arm` → `build/arm/` | `riscv` → `build/riscv/` |
| ELF | `rp2350-unix-lite.elf` | `rp2350-unix-mixt-rv.elf` |
| Lean boot (`PICO2_NO_PSRAM=1`, default `all`: 64 seeded files) | Runs the short self-test (`bigcpp`, `exec -l`), then the interactive shell; full PSRAM/flash self-test skipped; streamed flash cache active; board tests via `shell.sh --test` | Same lean boot on the RISC-V root |
| `mux.py --test` / `test-shell.py` | `mux.py`: dynamic PTYs, SHM, keyboard/kill, dynamic `free` frame check (19/19 on WeAct); `test-shell.py`: shell/FAT32, `vtest`, `shm_cpp`, `shx`, 14 shared-library test apps (48/48 on WeAct); `--mat` adds both 1000x1000 solvers plus the native-root `smp_mat_clean` and `smp_mat_cpp` solvers; optional `huge` pair runs when present on the card | Same on the RISC-V root |

Both roots share the guest mailbox at `0x2007F000` (1 KB) and the guest
stack top at `0x20080000`.

The SRAM figures and build sizes below are from the current Pico 2 `pico2`
CMake builds (`weact-rp2350` has its own values below and in
`README-PICO2.md`); before the code-in-flash change the CMake images of all four profile/root
combinations were flashed and validated on a WeAct RP2350B board (19/19
`mux.py --test`, 48/48 `test-shell.py` each); now a Pico 2 runs the boot
self-test with `--all` and the test apps at 219 / 0 ARM and 219 / 0 RISC-V
(28 December 2026).

**SRAM use** (no-PSRAM build, default 64-file seed set). ARM root (`pico2`):
RAM is 496 KB (`0x20000000`–`0x2007C000`); the next 16 KB
(`0x2007C000`–`0x20080000`) hold `rv_sup`, the mailbox and its stack; the
final 8 KB of 520 KB SRAM (`0x20080000`–`0x20081FFF`) is unused by the
linker map. The µOS++ heap is 32 KB and boot stack 8 KB (`unix.ld`);
16,376 B remains free between the linker stack top (`__StackTop`
`0x20078008`) and `0x2007C000`. RISC-V root (`pico2`): RAM is 488 KB
(`0x20000000`–`0x2007A000`); the next 24 KB hold `arm_sup` 20 KB, the
mailbox and stack; after `.data`/`.bss` and the irq/boot stacks the µOS++
heap is 49,584 B (~48 KB, `0x2006de50`–`0x2007A000`, link assert ≥48 KB).
`weact-rp2350` has 16,216 B ARM spare (`__StackTop` `0x200780a8`) and a
49,456 B RISC-V heap (`0x2006ded0`–`0x2007A000`). Kernel code stays in flash
on both. Static `.bss` includes the shared SRAM arena (224/192 KB `pico2`,
224/192 KB WeAct; 56/48 or 56/48 × 4 KB frames when idle, 64 KB TLB floor),
48 SRAM 2 KB page tables (96 KB), 32 KB swap bitmap and 24 KB SRAM cache
globals. The apps' memory is the SRAM pool inside that arena: 160/128 KB
`pico2`, 160/128 KB WeAct. Cached apps stream code/libraries to flash and
use pool blocks for heap + stack. `max_procs` caps processes at 3
(`pico2`) / 5 (WeAct); each process descriptor (about 0.9 KB) comes from
the SRAM pool (`docs/cpp_apps_design.md` §8).

# 4. One Source File, Two Builds: What Actually Differs

`main.cpp` checks one thing: is the compiler building for RISC-V
(`__riscv` is defined)? If yes, it sets `ROOT_RV = 1`. From that single
switch it derives a set of names, and the rest of the code uses only the
names:

| Name | ARM root | RISC-V root |
|---|---|---|
| `ROOT_NAME` | `"ARM"` | `"RISC-V"` |
| `NATIVE_ARCH` / `GUEST_ARCH` | `"ARM"` / `"RV32"` | `"RV32"` / `"ARM"` |
| `ARCHSEL_NATIVE` / `ARCHSEL_GUEST` | `0x0` / `0x2` | `0x3` / `0x1` |
| `GUEST_SUP_BIN` / `GUEST_SUP_BASE` | `rv_sup` / `0x2007C000` (its flash part: `0x102F0000`) | `arm_sup` / `0x2007A000` |
| `ENTRY_ISA_BIT` | `1` (Thumb bit for Arm entry points) | `0` |
| `cpu_mb()` | `dmb` | `fence rw, rw` |
| `cpu_sync_i()` (before running new code) | `dsb sy; isb` | `fence rw, rw; fence.i` |

Beyond that, only three places have a real `#if ROOT_RV`:

1. **Starting Core 1 through the boot ROM.** Arm uses `sev` to wake the
   other core's boot ROM; Hazard3 uses `h3_unblock()`.
2. **Start-up order.** On Pico 2 there is no PSRAM. The RISC-V root runs
   from flash, so it brings up SD/FAT32 and the MMU **before** Core 1 starts
   fetching code from flash; the ARM root launches Core 1 first and then
   initializes the MMU/SD path.
3. **Guest launch details.** The ARM root masks Core 0's SIO FIFO interrupt
   while the FIFO carries the boot-ROM launch words (that FIFO is also its
   IPI); the RISC-V root's IPI is the CLINT, so it does not need to.

The boot self-test names apps by **role**, not by file name: `N_HELLO`,
`N_SMP`, `N_PROD` ... are the native apps; `G_HELLO`, `G_PROD`, `G_CASE` ...
are the guest apps. On the ARM root `N_HELLO` is `hello-arm.elf` and `G_HELLO` is
`hello-riscv.elf`; on the RISC-V root it is the other way round. So the same
checks test native apps natively and guest apps through the Core 1 switch on
both roots.

# 5. How Core 1 Changes ISA While the OS Keeps Running

## 5.1 The story in plain English

Think of Core 1 as a second cashier in a shop. Normally both cashiers serve
the same queue (the shared ready list). When a customer arrives who speaks
another language (a guest app), the shop does not hire a third cashier: it
sends cashier 2 to change into a different uniform (switch ISA), and from
then on cashier 2 serves only the foreign-language customers, while
cashier 1 serves everyone else. When the last foreign customer leaves,
cashier 2 changes back and rejoins the shared queue. Nobody is told "you may
only go to cashier 1": the queue simply has one cashier for a while.

## 5.2 Step by step: entering the guest ISA (`core1_enter_guest()`)

Triggered by `exec`/`spawn` of the first guest app.

1. **Take Core 1 offline.** `os::rtos::scheduler::cpu_online(1, false)`.
   From its next switch Core 1 runs only its idle thread; the thread it was
   running goes back to the shared ready list, where Core 0 picks it up.
   **No thread's affinity changes** — `ps` keeps showing `AFF=0+1`.
2. **Get off Core 1.** If the calling thread itself is on Core 1, it yields
   until it is running on Core 0.
3. **Wait for Core 1 to be idle.** Core 0 sends IPIs to Core 1 until
   `current_thread_[1]` is Core 1's idle thread (up to 40 ms, otherwise the
   switch is cancelled with an error and Core 1 goes back online).
4. **Load the guest supervisor** (`rv_sup` or `arm_sup`) into its reserved
   SRAM and clear the mailbox at `0x2007F000`.
5. **Write `ARCHSEL`** (`0x2` on the ARM root, `0x1` on the RISC-V root).
6. **Reset Core 1** by pulsing `PSM_FRCE_OFF.PROC1` (bit 24 of
   `0x40018004`) and hand it to the boot ROM with the standard 6-word SIO
   FIFO launch sequence `{0, 0, 1, vector table, stack top, entry}`.
7. **Wait for the guest supervisor to say hello**: it writes its magic word
   into the mailbox (`"RV32"` = `0x52563332` or `"ARM3"` = `0x41524D33`)
   within about 1 ms.
8. A Core 0 thread called **`guest-proxy`** now serves the guest's
   requests (memory accesses to VRAM, printing, files, shared memory).

## 5.3 Step by step: going back (`core1_leave_guest()`)

Triggered when the last guest app exits or is killed.

1. Ask the guest supervisor to stop (`sup_halt_req = 1`) and wait until it
   reports `sup_halted`.
2. **Relaunch Core 1 as a native core**: restore `ARCHSEL` to the native
   value, rebuild Core 1's idle thread context, reset Core 1 into the
   kernel's secondary-core start, reinstall its MMU trap window (MPU on Arm,
   PMP on RISC-V), and re-enable IPIs.
3. **Bring Core 1 back online**: `cpu_online(1, true)` plus an IPI. Core 1
   immediately starts taking threads from the shared ready list again.

The boot self-test does this **8 times** and checks every time that no
native thread was pinned and that Core 1 really comes back into the
scheduler.

## 5.4 Which core runs a woken thread (wake placement)

Only Core 0 runs the system clock, so every "sleep is over" event happens on
Core 0. Older µOS++ code then simply rescheduled Core 0, which usually had
nothing to do and grabbed the thread at once: Core 1 almost never got work,
and light apps always printed `cpu=0`. The kernel now checks whether another
online core allowed for that thread is idle; if so, it sends that core an
IPI and lets it take the thread. Two self-test checks prove it on the board:
two busy threads run one per core, and `smp-arm.elf`'s sleeping threads report
`cpu=1` in 23 of 25 steps (5 of 25 before the change).

# 6. Building, Flashing and Using It

> The full code-organisation tree (main.cpp subsystems, libtlb_smmu files,
> libunix/apps/supervisors, CMake targets, generated files and profile JSON
> validation) is in
> [`code_organization_and_build.md`](code_organization_and_build.md).

## 6.1 What you need, and building with CMake

| Tool | Where it comes from |
|---|---|
| Arm GCC `15.2.1-1.1.1` | xPack `@xpack-dev-tools/arm-none-eabi-gcc`, in `xpacks/.bin/` |
| RISC-V GCC `15.2.0-1.1` | xPack `@xpack-dev-tools/riscv-none-elf-gcc`, in `xpacks/.bin/` |
| OpenOCD `0.12.0-7.1` (RP2350 support) | xPack `@xpack-dev-tools/openocd`, in `xpacks/.bin/` |
| CMake `3.31.9`, Ninja `1.13.1` | xPacks `@xpack-dev-tools/cmake`, `ninja-build`, in `xpacks/.bin/` |
| xpm, Git | `PATH` |
| Python 3 | `cmake/seed-apps.py`, `mux.py`, `xfer.py`, `term.py`, `test-shell.py` |
| µOS++ IIIe SMP | cloned by `scripts/clone-deps.sh` (below) |

Both roots need both compilers: each root also builds the other ISA's apps
and guest supervisor.

**Installing the tools (once).** The three xPacks are pinned in
`package.json`:

```sh
xpm install          # links them into xpacks/.bin/
```

`xpm` keeps xPacks in its global store (`~/.local/xPacks`), so a version
already there is only linked, not downloaded.
- **Builds:** the presets put `xpacks/.bin` first in `PATH`, and the
  configure step stops if the compiler does not come from there.
- **Flashing:** `shell.sh` uses `xpacks/.bin/openocd`, and runs
  `xpm install` itself if the folder is incomplete.

The project has no machine-specific paths.

**Fetching µOS++ (once).** `scripts/clone-deps.sh` clones only the four
packages the two roots use, from `https://github.com/dan-maio`. They go into
`build/xpacks/@micro-os-plus/`, the folder layout `xpm run link-deps` makes in
the µOS++ tests:

| Package | Branch | CMake target used |
|---|---|---|
| `micro-os-plus-iii` | `smp-development-8.1` | `micro-os-plus::iii` (kernel) and its `tests/platforms/` board files |
| `micro-os-plus-iii-cortexm` | `smp-development-8.1` | `micro-os-plus::cortexm-rp2350` (ARM root) |
| `micro-os-plus-iii-devices-rp2xxx` | `smp` (no 8.1 branch) | `micro-os-plus::soc-rp2350` (ARM root) |
| `micro-os-plus-iii-riscv` | `smp-development-8.1` | `micro-os-plus::riscv` (RISC-V root) |

History (mmu-pico2, no longer used here): kernel `smp-2026-11-27`,
ports `smp`.

It applies no patch: these branches hold all of this project's changes since 1
January 2027, and the files in the `merged/` folders of `patches/` are history
(`patches.md`). The CMake configure runs `clone-deps.sh`. These changes are:
- `scheduler::cpu_online()`, CPU hot-plug: Core 1 leaves scheduling for a
  guest app and joins it again afterwards (Section 5);
- wake placement (Section 5.4);
- two fixes of the platforms' PSRAM code: no `++` on a volatile delay
  counter (`-Wvolatile`), and the ARM root really drains the direct-mode
  RX FIFO;
- multicore guard-counter volatile fix (`-Wvolatile`);
- mutex-before-scheduler kernel-lock fix (README §5.1).

Running the script again changes nothing. The branches and the URL can be
changed with `UOS_KERNEL_BRANCH`, `UOS_CORTEXM_BRANCH`, `UOS_RISCV_BRANCH`,
`UOS_RP2XXX_BRANCH` and `UOS_GIT_BASE`.

**Building.** One CMake preset per root selects the toolchain file (from the
µOS++ tests) and the build folder:

```sh
cmake --preset arm   && cmake --build --preset arm     # build/arm/rp2350-unix-lite.elf
cmake --preset riscv && cmake --build --preset riscv   # build/riscv/rp2350-unix-mixt-rv.elf
```

The options are given with `-D` at configure time. `shell.sh` passes them from
its own options:

| Option | Default | Meaning |
|---|---|---|
| `PICO2_NO_PSRAM` | `ON` | standard Pico 2: no PSRAM, SRAM L2 table pool, lean boot, streamed flash app cache with SRAM cache globals (data files off on pico2) |
| `SYS_KHZ` | `250000` | system clock, kHz |
| `SD_SPI_MHZ` | `12` | SD clock (`--sd-mhz`; 12 MHz validated on Pico 2) |
| `SD_PIO_SDIO` | `OFF` | rejected when `ON` on standard Pico 2 (external microSD is SPI0 GPIO16-19 only) |
| `INTERACTIVE_SHELL` | `ON` in the presets | `OFF` = non-interactive; on Pico 2 it runs the short boot self-test, then exits (upstream PSRAM build runs the full self-test) |
| `EXTRA_DEFS` | empty | extra definitions, a `;` list (e.g. `UNIX_SWAP_KIND=TLB_SWAP_SDCARD`) |
| `UOS_XPACKS_DIR` | `build/xpacks` | where `@micro-os-plus/` is |
| `ARM_GCC`, `RV_GCC` (found, not cache options) | `xpacks/.bin` | the compilers for the apps, looked up only in `xpacks/.bin` |
| `APPS` | `all` | built-in/test apps + library fixtures in the image and on the card: `all`, `none`, or names (`--all`, `--apps`, 6.2.1) |
| `EXTRA_APPS` | empty | your own prebuilt apps, absolute paths, a `;` list (`--app`, 6.2.1) |

The OS's sizes (`frames_kb = 64`, `max_procs = 3`, `guest_max_tasks = 3`,
SRAM configured pools 160/128 KB , default stack 8 KB, heap 4 KB, thread stack 2 KB,
`l2_tables = 48`, `vram_window_mb = 32`, flash 4 MB, app store `0x10300000`
1 MB) are in `os_config.json`, turned into `gen/os_config.h` at configure
time (README §6.6). The PSRAM keys remain for schema compatibility but are
unused with `PICO2_NO_PSRAM=1`.

The image is made of µOS++-style INTERFACE libraries. Their sources are
compiled into the one ELF, with its flags:

| Target | Defined in | What |
|---|---|---|
| `micro-os-plus::iii` | the kernel clone | µOS++ IIIe SMP kernel |
| `micro-os-plus::cortexm-rp2350`, `micro-os-plus::soc-rp2350` / `micro-os-plus::riscv` | the port clones | the port of each root |
| `micro-os-plus::board` | `cmake/board-rp2350-arm.cmake` / `cmake/board-rp2350-riscv.cmake` | the kernel's `cortexm-pico2` / `riscv-pico2` files, pins, clock, CPU flags |
| `tlb-smmu::tlb-smmu` | `tlb_smmu/CMakeLists.txt` | `libtlb_smmu` for the root's ISA and SD backend |

The apps, the solvers and the guest supervisor are built by
`cmake/guest-apps.cmake` with both compilers (Section 8.9). Because
`libtlb_smmu` is not an archive here, the linker scripts (`unix.ld`,
`root-rv/unix_rv.ld`) find its code by object path (`*/tlb_smmu/src/*`), to
place it in SRAM as before.

## 6.2 The everyday way: `shell.sh`

`shell.sh` is at the top of `mmu-pico2` (`/home/dan/Downloads/PICO2/mmu-pico2`). The host tools it calls
are in `tests/rp2350-unix-mixt/`.

```sh
cd /home/dan/Downloads/PICO2/mmu-pico2

./shell.sh --root arm            # build + flash ARM root (no PSRAM, SPI0 12 MHz, all seeds)
./shell.sh --root riscv          # build + flash RISC-V root (same defaults)
./shell.sh --root riscv --mux    # ... then the split-screen terminal (6.5)
./shell.sh --root arm --pty      # ... then real Linux pseudo-terminals (6.5)
./shell.sh --root arm --sd-mhz 12  # SD clock (12 MHz validated)
./shell.sh --dev /dev/ttyACM1 --attach     # explicit serial device (otherwise auto-detected CMSIS-DAP)

./shell.sh --attach              # talk to the board that is already running
./shell.sh --mux                 # split-screen on the running board (no flash)
./shell.sh --pty                 # Linux PTYs on the running board (no flash)
./shell.sh --test                # mux.py --test + test-shell.py
./shell.sh --push myapp-arm.elf      # copy a file to the SD card over UART0
./shell.sh --pull HELLO.LOG      # copy a file from the SD card to the PC
./shell.sh --cmd "ls"            # run one shell command and print the reply
```

What `./shell.sh --root ...` does, in order:

1. **Builds** the interactive version of the chosen root with CMake (6.1):
   `cmake --preset <root> -DSYS_KHZ=... -DSD_SPI_MHZ=... -DSD_PIO_SDIO=...
   -DINTERACTIVE_SHELL=ON -DAPPS=... -DEXTRA_APPS=...`, then
   `cmake --build --preset <root>`, in
   `build/arm` or `build/riscv`. If µOS++ is not there yet, it first runs
   `scripts/clone-deps.sh`. Changing `--sd-mhz` reconfigures the same folder,
   and CMake recompiles what the change affects (`--sdio` is rejected on
   standard Pico 2).
   If the built image is the same as the one `shell.sh` flashed last (same
   root, same SHA-256 of the ELF, kept in `build/.flashed`), the flash is
   skipped: the board is only reset (step 2, then `reset run` without
   `program`), so it boots again and re-enters the shell (the lean Pico 2
   boot skips the full self-test). `--flash`
   flashes anyway, e.g. after `run.sh` flashed the board.
2. **Rescue reset** through OpenOCD (`set RESCUE 1`): brings the chip back
   into a known state, whatever it was running (even RISC-V).
3. **Flashes** the ELF (Section 7.2) and starts it.
4. Opens `/dev/ttyACM0` with `term.py` (plain shell), `mux.py` (split
   screen) or `mux.py --pty`.

After every reset the Pico 2 **lean boot** skips the full PSRAM/flash
self-test, initializes the hardware/SD/FAT32, seeds the files, runs the
short self-test (`bigcpp`, `exec -l`) and prints
`Interactive shell ready on UART0`. With `--mux`/`--pty`, `mux.py` waits
quietly for that idle prompt before switching to framed mode.

Close your own serial terminal before using `--mux` or `--pty`: two programs
reading the same port split the bytes between them.

### 6.2.1 Choosing the apps on the SD card: `--all`, `--apps`, `--app`

**By default (`APPS=all`), `shell.sh` seeds 64 files**: 14 built-in apps
(`hello`, `vmem`, `smp`, `prod`, `cons`, `quiet`, `case` for both ISAs),
`mat-arm.elf`/`mat-riscv.elf` plus the portable C/C++ two-thread
`smp_mat_clean_arm.elf`/`smp_mat_clean_rv.elf` and
`smp_mat_cpp_arm.elf`/`smp_mat_cpp_rv.elf`, 2 `shm_cpp` apps, 16 shared-library test apps (`sa`, `sb`,
`sh-cppsh`, `cb`, `shx`, `myl-fmif-myl1-myl2`, `pc-prov-cons`, `alt` for both ISAs) and 26
`.lib` fixtures (`shp`, `shq`, `shc`, `cppsh`, `cbk`, `fmif`, `myl1`, `myl2`,
`prov`, `cons`, `m`, `alt1`, `alt2` for both ISAs). They are written to the SD card at every boot:

```sh
./shell.sh --root arm                                   # all seeded files (default)
./shell.sh --root arm --all                             # also bigcpp and its libraries (76 files)
./shell.sh --root arm --apps "hello-arm mat-arm mat-riscv"     # only these apps
./shell.sh --root riscv --app ../myapp-arm.elf              # only your app
./shell.sh --root arm --apps "hello-arm hello-riscv" --app ~/x/a-arm.elf --app ~/x/b-arm.elf
```

- **Default** (`APPS=all`): all 64 files above; **`--all`** adds `bigcpp` and
  its three libraries for both ISAs (72). The upstream examples (CALC,
  OPER, TPC, TPC-SPLIT, CPPDEMO, CPPEH, UOSAPI, FMAP, BIG and the
  remaining `libs/` fixtures) are not part of the lean Pico 2 seed set.
- **`--test` with `--root` implies `--all`**; `--test` without `--root`
  tests the running board.
- **`--apps "LIST"`** (CMake `APPS`): names of built-in/test apps separated
  by spaces or commas; case and `.elf` do not matter. `all` seeds all apps
  and libraries; `none` seeds none. An unknown name stops configure and
  lists the known names.
- **`--app FILE`** (CMake `EXTRA_APPS`): prebuilt app or library, written
  under its file name; absolute or relative to the caller's folder. Name at
  most 63 chars of letters/digits/`-`/`_`, one dot, not duplicate a seeded
  name or `README.TXT`. An app file may be up to the app store's size (1 MB
  `pico2`, 12 MB WeAct); libraries may be up to 1 MB.
- **Only chosen apps/libraries are compiled** into flash; the boot log lists
  them under `Installed apps (N):`.
- **They are rewritten at every boot.** Other files on the card stay until
  `rm`; `rm` supports wildcards `*`/`?`.
- **`README.TXT`** is written at every boot.
- **The lean boot does not run the full self-test**; use `shell.sh --test`
  (`mux.py --test` + `test-shell.py`; `test-shell.py ... --mat` adds the
  four long solvers).
- `shell.sh` always passes `-DAPPS=... -DEXTRA_APPS=...`; direct CMake
  defaults to `APPS=all`.

## 6.3 Automated testing: `run.sh` (upstream self-test reference)

> On the Pico 2 lean build the full self-test is skipped at boot, and
> `PICO2_NO_PSRAM=1` makes a non-interactive build exit after the lean init.
> Use `./shell.sh --test` for the Pico 2 board tests. The `run.sh` flow below
> is historical/upstream reference only: this port hard-codes
> `PICO2_NO_PSRAM=1` in its board files, so it does not build an upstream
> PSRAM self-test image.

```sh
cmake --preset arm -DINTERACTIVE_SHELL=OFF -DAPPS=all -DEXTRA_APPS= \
  && cmake --build --preset arm                       # upstream self-test reference
UOS_TESTS=$PWD/build/xpacks/@micro-os-plus/micro-os-plus-iii/tests \
OPENOCD=$PWD/xpacks/.bin/openocd \
  ../tlb_smmu/tests/rp2350-unix-lite/run.sh $PWD/build/arm/rp2350-unix-lite.elf
```

`run.sh` is not part of this folder. It stays in
`mmu/tlb_smmu/tests/rp2350-unix-lite/` of the original tree. It takes the ELF
as its argument; give an absolute path, because the script changes to its own
folder. Set its two variables for your machine:
- `UOS_TESTS`: it reads the OpenOCD config
  `$UOS_TESTS/platforms/cortexm-pico2-pizero/openocd.cfg`, which the kernel
  clone has;
- `OPENOCD`: its default is under the Desktop µOS++ build.

`-DAPPS=all -DEXTRA_APPS=` matter: the build folder keeps the values of
the last `shell.sh` run (usually `APPS=all`, the default 64 files in this
port), and the upstream self-test expects its own built-in/example apps.

The self-test build uses the same `build/arm` folder as the interactive one.
To go back, configure with `-DINTERACTIVE_SHELL=ON` again, or run
`shell.sh`.

`run.sh` flashes the self-test build and keeps OpenOCD attached with
**semihosting** on Core 0, so the board's output appears in your terminal and
in `run.log` next to the ELF. Two things to know:

- While it runs, `/dev/ttyACM0` is silent (the probe is busy).
- No thread is pinned, so the shell may finish the self-test **on Core 1**.
  Core 1's lines are not copied to semihosting (only to the UART), so the log
  may end without a `RESULT:` line although everything passed. The final
  verdict is in SRAM; read it over SWD (Section 7.4): `s_fail` must be `0` and
  `s_pass` must be `71` (`0x47`).

The RISC-V root has no `run.sh`: the xPack OpenOCD cannot debug the Hazard3
cores over the Arm debug port. Use `./shell.sh --root riscv --apps all` and
read the self-test result on the UART (the last lines are `Totals: checks ...
pass / 0 fail ...` and `RESULT: PASS`; with `--all`, CPPDEMO, CPPEH and the
ARM library test apps run as ARM guests on Core 1, with `arm_sup`'s C++
runtime).

## 6.4 The shell

Prompt `rp2350-arm:/# ` (ARM root) or `rp2350-riscv:/# ` (RISC-V root), full line editing (arrows, Home/End, Delete,
16-entry history, `Ctrl-C`, `Ctrl-L`). Commands:

| Command | What it does |
|---|---|
| `help` | list the commands, one command per line |
| `uname` | OS name, root ISA, clock, and active SD driver mode/clock |
| `arch` | live `ARCHSEL_STATUS`, which ISA each core runs, switch count, CPUs online |
| `ls`, `cat <f>`, `write <f> <text>`, `rm <f> [...]` | FAT32 files on partition 1; `rm` takes several names and the wildcards `*` / `?` (`rm *.LOG`) |
| `echo <text>` | print the text |
| `rx <f> <size>`, `tx <f>` | CRC32-checked file transfer (used by `xfer.py`) |
| `exec [-u] [-l lib]... <bin> [arg]` | start one app in the background (native or guest, decided by its header); `-u`: in user mode (Section 6.4); `-l`: that library file answers first (`docs/libraries.md`) |
| `spawn <b1> [b2..]` | start up to `max_procs` apps at once (3 `pico2` / 5 WeAct) |
| `ps` | processes: PID, ARCH, TTY, threads, affinity, ASID, state |
| `maps <pid or name>` | the memory of a process: code, globals, heap, stacks, and each mapping in the window with how much of it is in SRAM frames and in the swap |
| `kill <pid>`, `kill <name>`, `kill all` (several allowed), `kill -9 ...` | ask apps to stop (they see `should_stop()`), then reap them; one that has not ended after 10 s, or any with `-9`, is ended by force |
| `wait` | wait until all apps have finished (`Ctrl-C` aborts) |
| `shm`, `shm rm <name>`, `shm clear` | list / remove shared-memory segments |
| `flash` (or `flash ls`), `flash rm <name> [...]`, `flash clear`, `flash put <file> [name]`, `flash test`, `flash check`, `flash stress`/`pctest`/`evtest` | flash app-store commands (active on both no-PSRAM profiles): lists/drops/clears streamed `FK_APP`/`FK_LIBFILE`/`FK_LIBSHARE` entries; `flash put`/data files are enabled on `weact-rp2350` (`flash_data_files=1`) and disabled on `pico2` (`=0`); diagnostics use the same flash writer |
| `free` | TLB frames, the shared SRAM arena/process pool (`Proc Pool`), 32 MB VRAM window with 48 SRAM page tables, flash (4 or 16 MB, kernel image + app store), 24 KB SRAM Cache Data, SD swap (1 GB partition or none), and TLB statistics |
| `sdbench` | live 256 KB (`64 × 4 KB`) microSD write/read + word-verify (SPI0 12 MHz; no PSRAM benchmark on Pico 2) |
| `vtest` | 1 MiB `new[]`/`delete[]` + 1 MiB `.vram_bss` test of the kernel's own virtual memory |
| `bench <app> [runs]`, `lib [ls]`, `lib rm <name.lib>` | benchmark an app; list library files / remove store entries; on Pico 2 `lib rm` drops the cached `FK_LIBFILE` copy as well as any linked app/unit entries |
| `mux on`, `mux off` | framed multi-terminal mode (used by `mux.py`) |
| `exit` | leave the shell (the board keeps running; `--attach` again later) |

The seeded apps (both roots; 38 app files plus 26 `.lib` files, 64 total) are
on the SD card when built with `--all` or `--apps` (Section 6.2.1):

| Arm (`.ELF`) | RISC-V (`.ELF`) | What it shows |
|---|---|---|
| `hello-arm.elf` | `hello-riscv.elf` | maps 4 MB of VRAM, checks it, writes `HELLO.LOG` / `HELLORV.LOG` |
| `quiet-arm.elf` | `quiet-riscv.elf` | headless (never prints, gets no window), writes `/XXX.TXT` |
| `case-arm.elf` | `case-riscv.elf` | keyboard: swaps the case of what you type in its window |
| `smp-arm.elf` | `smp-riscv.elf` | two threads verifying 8 MB of VRAM (threads only when native) |
| `prod-arm.elf` | `prod-riscv.elf` | shared-memory producer on segment `ipc0` |
| `cons-arm.elf` | `cons-riscv.elf` | shared-memory consumer on `ipc0` |
| `vmem-arm.elf` | `vmem-riscv.elf` | 16 MB VRAM loop that forces SD swap traffic |
| `mat-arm.elf` | `mat-riscv.elf` | 1000x1000 float linear solvers: block LU on the Arm FPU / SOR in software float (Section 8.9); 16 KB stack, need raw SD swap |
| `smp_mat_clean_arm.elf` | `smp_mat_clean_rv.elf` | portable C two-thread parallel block linear solver (N=1000, B=40; native root; 8 KB stack + 8 KB worker stack; as a guest it falls back to single-thread mode and prints `[SMP-MAT] eliminate block k / 24 row r / n` after each row block); compiles standalone on Linux (`cc -O2 -pthread smp_mat_clean.c`) with a thin UnixLite platform layer; checks the solution against x_true |
| `smp_mat_cpp_arm.elf` | `smp_mat_cpp_rv.elf` | portable C++ version of the same N=1000, B=40 solver; same guest single-thread per-row progress lines (`[SMP-MAT] eliminate block k / 24 row r / n`); builds on Linux with `g++ -O2 -std=c++20 -pthread smp_mat_cpp.cpp` (std::thread/mutex/condvar/chrono platform layer, VRAM layer on UnixLite) |
| `shm_cpp_prod-arm.elf` | `shm_cpp_cons-riscv.elf` | portable C++ shared-memory producer/consumer example (`shm_cpp/`, two apps total) |
| `sa-arm.elf`, `sb-arm.elf`, `sh-cppsh-arm.elf`, `cb-arm.elf`, `shx-arm.elf`, `myl-fmif-myl1-myl2-arm.elf`, `pc-prov-cons-arm.elf` | same `-riscv.elf` names | shared-library/multi-library test apps (14 files) seeded with their 26 `.lib` fixtures |

Example session on either root (shown with the ARM root's prompt):

```text
rp2350-arm:/# arch
rp2350-arm:/# exec hello-riscv.elf                      # native on the RISC-V root, guest on the ARM root
rp2350-arm:/# spawn prod-arm.elf cons-riscv.elf         # Arm producer -> shared memory -> RISC-V consumer
rp2350-arm:/# ps
rp2350-arm:/# kill all
rp2350-arm:/# shm rm ipc0
rp2350-arm:/# spawn mat-arm.elf mat-riscv.elf       # the two solvers together, one window each
```

### Files, pipes and redirection

A command line can send an app's descriptor 1 to a file or to another app:

| Form | Meaning |
|---|---|
| `cmd > file`, `cmd >> file` | write its output to a new file, or add it to the end of one |
| `exec app < file` | descriptor 0 reads the file |
| `cmd \| app \| app` | a 1 KB pipe between each two; native and guest apps can be mixed; the first may be a shell command (`cat F \| app`) |

Leave a space on both sides of `|`, `<`, `>` and `>>`. A file has many readers or one
writer (else `EBUSY`), and an open file cannot be removed. An app that writes to a pipe
nobody reads any more is asked to stop.

### When an app misbehaves

An access outside its memory, an illegal instruction, a stack overflow or a
bad pointer given to the OS ends **that app**, with a line such as

```text
[guard-arm.elf] fault: bus error at 0x65432100, pc 0x1031724a (its code + 0x24a): ended (pid 3)
```

The exit code is -11 (0xfffffff5), for a guest -99 (0xffffff9d), after `kill -9` it is -9.
`kill` asks; an app that has not ended after 10 s is ended by force. `kill -9` does not ask.
Limits: a fault while the kernel is locked, or in OS code that holds a mutex, still stops
the system (what the mutex protects may be half changed). Except the files' locks: a
privileged app that gives a file transfer a bad buffer faults in the OS while it holds the
file system's mutex (`s_fs_mtx`), maybe the descriptors' (`s_fd_mtx`), and for a transfer
straight to the card the card's own lock (SIO spinlock 30, interrupts masked; the port
notes which core holds it). The app ends with -11 and gives them back: the file system is
mounted again (its cached FAT sector dropped), the card is initialised again before its
next transfer. What the transfer was changing may be half written (a file, lost clusters).
An app that runs privileged (all,
unless they ask for user mode, below) can write into the OS's own SRAM, and that is not
caught. The test app is `tests/rp2350-unix-mixt/guard`.

A stack overflow is caught at once on both roots, in each thread of a native app: on ARM
by `PSPLIM`, on RISC-V by a PMP guard. The guard is PMP entry 2, which Hazard3's
`PMPCFGM0` applies to M-mode too: it refuses the 64 bytes at the bottom of the running
thread's stack. Below them is the area where that thread's trap frame goes (kernel patch
riscv-0002), so the fault does not write on the stack that overflowed. That costs about
230 bytes of each stack. A function with more than about 200 bytes of locals may still
jump over the guard; µOS++'s magic word at the very bottom then still shows it at the next
thread switch.

A guest's stack is checked too, by its supervisor: `arm_sup` runs each task on `PSP` with
`PSPLIM` at its stack's bottom (the scheduler and the handlers stay on `MSP`); `rv_sup`
refuses the 64 bytes at its stack's bottom with PMP entry 1 (also applied to M-mode) and
takes traps on a stack of its own (`mscratch`). Either way the task ends with -99.

### User mode: an app without privilege

`exec -u app` runs a native app (ARM or RISC-V root) in **user mode**. An app can also ask for
it itself: `UNIX_APP_NEEDS (.flags = UNIX_NEEDS_USER);`. The other apps run as before.

Such an app can use only:

| Memory | Access |
|---|---|
| the flash | read, execute (it can read the OS's code, not change it) |
| its globals, heap and stack (blocks of the SRAM pool) | read, write |
| its mappings in the 32 MB window | as mapped, through the usual trap |

Everything else ends the app with exit code -11: the OS's SRAM, other apps, the
peripherals, the MPU, the boot ROM.

How it works (`tests/rp2350-unix-lite/user_mode.hpp`, the same code as in
`cortex-m33-pico2`, where it was written first):

- **Privilege, ARM root:** the app's thread has `CONTROL.nPRIV = 1`. The MPU gives it regions 2 to 7
  (the flash and up to five blocks); regions 0 and 1 are the window's trap. The kernel's
  switch hook changes both at each thread switch.
- **Privilege, RISC-V root:** the app runs in U-mode. Hazard3's 8 PMP entries are NAPOT
  only (a power of two each): entry 0 traps the window, 1 shuts µOS++'s code (see below),
  6 opens the flash, 7 refuses everything else (also the peripherals and the boot ROM,
  which the chip opens to U-mode by itself). Entries 2 to 5 are for the app's blocks. A
  block has any size: so the OS loads the largest fitting piece when the app first touches
  it, as a TLB does. No SRAM is lost to alignment.
- **System calls, ARM root:** the app gets its own `unix_api_t`, whose functions all go through one
  `svc` instruction. The handler gives privilege only to a thread that comes from that
  address. The call then runs on a separate 4 KB stack that the app cannot reach.
- **System calls, RISC-V root:** the same, with `ecall`. Every trap from U-mode saves the
  registers on the OS's stack of that thread (`RISCV_USER_MODE` in the port's `trap.S`), never on the app's. This code runs from SRAM
  (`root-rv/unix_rv.ld`), for speed.
- **Pointers:** the OS checks each pointer it is given against the app's own memory, so an
  app cannot make the OS read or write for it what it may not touch itself.

`malloc`, `calloc`, `realloc`, `free`, `new`, `delete`, `atexit` and C++ static guards
work in user mode: each is a small stub in flash, which goes through the gate when the code
runs without privilege (ARM `CONTROL.nPRIV`, RISC-V `tp`) and straight to the OS's function
otherwise, so the cached code of an app serves both. The OS checks the pointers they get
(the block to free, the guard word, the strings of a failed `assert`). When the heap grows,
the new block becomes one more of the app's regions (at most 5 in all: stack, globals and
heap, cached globals, library window, grown heap blocks); `atexit` functions run in user
mode.

A second thread (`sys_thread_create`) runs in user mode too. It has its own state and OS
stack, and its own stack in the app's heap, so it needs no region of its own. Both threads
see the same regions: when one grows the heap, the other gets the new region at its next
switch; on ARM a fault on it in the meantime loads the MPU again and runs the instruction
again (`tlb_port_user_access`). An overflow of the second thread's stack runs into the app's
own memory below it (other heap blocks, the main stack) before it faults: only the app's
memory is damaged.

The **µOS++ API** (`uosapi`) works in user mode too, on both roots, through a fault gate:

- µOS++'s code, with the OS's functions an app reaches through it (the import wrappers, the
  memory resource's and `app_thread`'s virtual functions), is linked into one range
  (`__uos_gated_start`..`__uos_gated_end`, `unix.ld`, `unix_rv.ld`). The MPU leaves that range
  out of what the app may execute; on RISC-V, PMP entry 1 shuts it: the range starts at the
  flash and is padded to a power of two (128 KB).
- A jump there from user mode is an instruction fault. If the address is the start of one of
  those functions (a sorted table built at boot from `gen/uos_exports.S`), the handler sends
  the thread to the gate as an `svc` (RISC-V: `ecall`) does, and the call runs with privilege
  on the OS stack: ARM r0-r3 and 4 words of the app's stack, RISC-V a0-a7; the result in
  r0-r1 / a0-a1.
- Inline µOS++ code in the app reads µOS++'s objects (`sysclock`,
  `memory::default_resource`): such a read, and the counters of the memory resource, are done
  by the fault handler for it (`tlb_port_user_mem`, RISC-V `tlb_port_user_access`), nothing
  else of the OS. On RISC-V its `interrupts::critical_section` (`csrrci`/`csrrsi mstatus`)
  does nothing, as on ARM, and `mhartid` reads the hart (`tlb_port_user_csr`); the trap
  nesting that `in_handler_mode ()` reads is 0 for it.
- `scheduler::lock ()` / `locked ()` called from user mode only keep the state for that
  thread: an app never holds the kernel's spinlock with interrupts masked. What it calls
  inside takes the lock itself.
- A µOS++ thread the app makes runs in user mode, with its own state and OS stack; its stack
  must be in the app's memory.
- Timers are refused (their function would run in the tick interrupt), with a message.
- The arguments are not checked (the gate does not know how many a function takes): this
  stops mistakes, not an attack.
- Each heap block is one MPU region, so in user mode the heap grows in steps 4 times bigger.

**C++ exceptions** work in user mode too (`cppeh` on ARM, `eh-cppeh-ehx` on RISC-V, thrown
across library modules). libsupc++ and the unwinder run in the app's thread, without
privilege, as they must unwind its stack. The four functions that use the OS's data go
through the gate: `__cxa_get_globals` (the exception state of a thread in user mode is in
its own stack block, `user_t::eh`), `__cxa_allocate_exception`, `__cxa_free_exception` (the
app's heap), and the unwinder's table lookup (ARM `__gnu_Unwind_Find_exidx`, RISC-V
`_Unwind_Find_FDE`, wrapped at link time). A throw reads libsupc++'s terminate and
unexpected handlers, and on RISC-V the unwinder's table of register sizes (filled at boot):
the fault handler does those reads for it. An uncaught exception ends the app through the
gate.

A **guest** runs in user mode too (`exec -u guard-riscv.elf mem` on the ARM root, `-arm.elf`
on the RISC-V root, `exec -u cppeh-arm.elf` with C++ exceptions, `exec -u eh-cppeh-ehx-riscv.elf` with
libraries). Its supervisor does it, with what fits in its small SRAM:

- **What it may touch:** its code (the app store), its block (globals, heap), its stack, its
  cached globals block, its libraries' window (PSRAM builds) and the regions its heap grew
  by; Core 0 puts the bounds of the first four in the task's mailbox slot
  (`rv_task_slot_t::user`). Its command line is copied to the top of its stack, as for a
  native app. Everything else ends it with -99, the window's trap works as before.
- **`arm_sup`:** `CONTROL.nPRIV`; MPU region 0 is the app store, 1 to 3 its blocks (loaded
  at each switch through the `RBAR_A1..A3` aliases, with `RNR` 0), 4 the C++ runtime
  (libsupc++, libgcc's unwinder, `.ARM.extab/exidx`: `__arm_urt_start..end` in
  `arm_sup.ld`), which it runs and reads but never writes. Region 5 is loaded at a fault
  with the library window or a grown heap region (the supervisor keeps the grown regions),
  and cleared at each switch. `arm_sup`'s table of tasks (`g_rt`) lives below its stack, at
  `0x2007F400` (`.bss_stk`), to fit.
- **`rv_sup`:** U-mode; PMP entry 6 is the whole flash (the app store and the C++ runtime in
  `rv_sup`'s flash part), 5 ahead of it refuses `rv_sup`'s own flash code (`.xip_text`,
  alone in a power of two at `0x102F0000`), 7 refuses the rest (and the hardwired ROM and
  peripheral entries), 2 to 4 hold the pieces of its blocks, window and grown heap regions it
  touched, loaded at its faults as for a native app and cleared at each switch.
- **C++:** the runtime runs in the guest's own thread; what in it uses the supervisor's
  data is a gate function (the supervisor's export table): `__cxa_get_globals` (the
  exception state is on the task's stack), `malloc` / `new`, and the unwinder's table
  lookup (ARM `__gnu_Unwind_Find_exidx`, RISC-V `_Unwind_Find_FDE`, wrapped). On RISC-V the
  reads of the unwinder's register-size table (filled at start) and of libsupc++'s handler
  words are done for it. Its constructors, destructors and `atexit` functions run with
  privilege, the constructors before the drop, the rest after its return. An exception's
  end (`_Unwind_DeleteException`, wrapped) runs through the gate too: its cleanup's `amoadd`
  on the reference count, run by a RISC-V guest in U-mode on Core 1 of the ARM root, did
  not complete (Core 1 could not even be halted), but it does in M-mode; that hang was in
  SRAM and its cause is not known.
- **Atomics of apps:** the same hang came back on the WeAct (`guard amo c`: an `amoadd` on
  a global right after a system call). So RISC-V apps are built without the A extension
  (`rv32imc`): an atomic is a call of `__atomic_fetch_add_4` and the like. A guest gets
  `rv_sup`'s (exported, so a task in U-mode runs them in M-mode through the gate): no
  hardware atomic, interrupts off, a load and a store (all of a guest's threads run on
  Core 1), and on the VMEM window Core 0 does them (`RV_RPC_VMEM_AMO`). A native app on
  the RISC-V root gets the kernel's (`g_app_exports`), with the hardware AMO.
- **Atomics on PSRAM:** PSRAM has no exclusive access: a hardware AMO there never ends (the
  core retries its write for ever). So a piece of PSRAM is loaded read only into a PMP entry
  for an app in U-mode (`rv_sup`, and a native app on the RISC-V root): its stores and AMOs
  fault and the trap does them, the AMOs under the SIO spinlock. The self-test runs an
  `amoadd` in U-mode on a global, the heap and the stack, native and guest (`guard amo`).
  `errno` is per task, on its stack.
- **System calls:** a call of the supervisor's `unix_api_t` (a copy on the app's stack) is an
  instruction fault; if the address is one of its functions, the call runs with privilege
  and returns through a small stub that drops it again. Its return from `app_entry` faults
  the same way and ends it with its exit code.
- **Pointers:** each pointer it passes is checked against its own regions (block, stack,
  globals block, window, the regions its heap grew by; the flash to read). Those its
  supervisor uses itself (`puts`, `atomic_add`, the size words of `read_file` and
  `flash_map`) it checks, and ends it with -99; those Core 0 uses (files, pipes, `shm_*`,
  `flash_map` names, `vread`/`vwrite` buffers) Core 0 checks, and ends it with -9. The
  runtime's own messages (`rt_fatal`) are copied to the task's stack first.
- `arm_sup` drops the privilege with `msr control`, then an `isb` and the branch into the
  app. It may not run its own code any more, so the branch faults and the fault handler
  makes it. An interrupt right after the `msr` returns to the `isb` without privilege: then
  that one faults. Until 1 January 2027 the handler knew only the branch, and the guest
  ended with -99 (seen once, `guard atomic`, `pc` at the `isb`); it takes both now.
- Its heap grows in user mode as with privilege; the self-test runs a guest with libraries
  in it and makes its heap grow until `new` fails.

- On the ARM root a switch saves 100 bytes below the stack pointer of a thread in user mode
  with privilege only if `TTT` shows they are in one MPU region it may write (patches.md,
  Cortex-M 0001); if not, it saves nothing and the thread goes on at `0xF0000000`, where it
  faults and ends (`guard spblk`: its stack pointer at the start of one of its own blocks).
- On the RISC-V root a stack overflow of a thread in user mode is seen when it touches the
  64 bytes at the bottom of its stack that no PMP entry covers (`user_guard`), and also when
  its `sp` is below them at its next fault or switch-out (`user_floor`, `guard spjump`).

A choice, not a gap left open: on the RISC-V root, a frame of more than about 64 bytes that
jumps past the guard, writes only the app's own memory and returns before the next fault or
switch is not seen (Hazard3 has no stack limit register). Closing it would need 4 KB without
access below every stack of an app in user mode (GCC's smallest stack-probe guard,
`-fstack-clash-protection`), up to about 24 KB of the Pico 2's 128 KB pool; it was judged not
worth that SRAM.

## 6.5 Terminals per app: the serial line, multiplexing and `mux.py`

### 6.5.1 One serial line, many terminals

The board has exactly **one** text connection to the PC:

- **On the board:** UART0 (pins GPIO0 = TX, GPIO1 = RX), 115200 baud, 8 data
  bits, no parity, 1 stop bit.
- **In between:** the CMSIS-DAP debug probe (Raspberry Pi Debug Probe or XV-Link) has a built-in
  USB-to-serial bridge wired to those two pins.
- **On the PC:** that bridge appears as **`/dev/ttyACM0`**.

The shell, every app, and the boot self-test all share this one line. Up to
3 apps can run at once and each may print and read the keyboard, so the
output must be kept apart and every key must reach the right program.
**Multiplexing** ("muxing") does that: each piece of text that crosses the
line carries a small label that says which terminal it belongs to.

There are two modes, switched by a shell command:

| Mode | Shell command | What travels on the line | Host tool |
|---|---|---|---|
| **plain** (default after boot) | `mux off` | ordinary text; everything (shell and apps) is mixed into one stream | `term.py` (`./shell.sh`), any serial terminal, `xfer.py` |
| **multiplexed** | `mux on` | every piece of text wrapped in a small frame with a channel number | `mux.py` (`./shell.sh --mux` or `--pty`) |

You never type `mux on` yourself: `mux.py` does it when it connects, and it
sends `mux off` when it quits, so the board is back in plain mode for the
next tool.

### 6.5.2 Channels

| Channel | Belongs to | When it exists |
|---|---|---|
| `0` | the root shell (`rp2350-arm:/# ` / `rp2350-riscv:/# `) and all kernel messages | always |
| `1` ... `8` | one app each | handed out **on demand**, see below |

An app starts **without** a terminal. The kernel gives it the lowest free
channel the **first time** the app prints (`puts`, `put_hex`, `put_dec`) or
reads the keyboard (`getc`, `getc_nonblock`). An app that never does either
(for example `quiet-arm.elf`) never gets a channel and never opens a window. All
threads of an app share its channel, on whichever core they run. A guest app
gets its channel the same way: its `puts` goes through the mailbox to
`guest-proxy` on Core 0, which writes it to the line.

When the app ends (it returns, or `kill` stops it) the kernel releases the
channel and the next app can reuse the number.

### 6.5.3 The frames on the wire

Two ASCII control characters mark a frame: **RS** (`0x1E`, "record
separator") starts it, **US** (`0x1F`, "unit separator") ends it. They never
occur in normal text: the kernel removes them from anything an app prints,
and `mux.py` removes them from anything you type.

**Board to PC:**

| Frame | Meaning | Example (shown with `<RS>`/`<US>`) |
|---|---|---|
| `RS` *ch* *text* `US` | output *text* for channel *ch* (`0`..`8`) | `<RS>0rp2350-arm:/# <US>` |
| `RS` `O` *ch* *pid*`:`*name* `US` | **open**: channel *ch* now belongs to app *name* with process id *pid* | `<RS>O13:mat-arm.elf<US>` |
| `RS` `C` *ch* *code* `US` | **close**: the app on channel *ch* ended with exit code *code* (hex) | `<RS>C10x0<US>` |
| `RS` `C` *ch* `K:`*code* `US` | **close, killed**: it was stopped by `kill` | `<RS>C2K:0x...<US>` |

Long output is cut into frames of up to about 300 bytes. Every frame is
written to the UART in one piece while holding the UART lock, so two apps
printing at the same moment on Core 0 and Core 1 can never mix their bytes
inside a frame; frames of different channels simply follow each other.

**PC to board:**

| Bytes | Meaning |
|---|---|
| plain bytes (outside any frame) | keyboard input for the **shell** (channel 0) |
| `RS` `I` *ch* *bytes* `US` | keyboard **input** for the app on channel *ch* (`1`..`8`) |

On the board, a small state machine reads the UART receive FIFO and sorts
the bytes: shell bytes go into the shell's 64-byte input buffer, app bytes
into the 64-byte input buffer of the process that owns that channel (bytes
for a channel nobody owns are dropped). It runs whenever the shell waits for
a key and whenever an app asks for one, so no interrupt is needed.

### 6.5.4 How an app uses its terminal

Output:

```c
sys->puts ("hello\n");              /* first call opens the window */
sys->put_dec ("step=", 7u);          /* prints "step=7" */
sys->put_hex ("val=0x", 0xBEEFu);
```

Input:

```c
int c = sys->getc ();               /* waits for a key typed in the app's window;
                                       returns -1 if the app is being killed */
int k = sys->getc_nonblock ();      /* a key, or -1 if none is waiting */
```

There is no line editing or echo for apps: `getc` returns every byte as it
is typed (`Enter` arrives as `\r`). If the app wants the user to see what
was typed, it prints it back itself; `case-arm.elf` is the example (it echoes
each key with its case swapped).

In plain mode (`mux off`) the same calls still work: output goes straight to
the UART mixed with everything else, and keys typed are all delivered to the
shell, so apps that wait for input see nothing. Use `--mux` or `--pty` for
interactive apps.

### 6.5.5 Using `mux.py`: split screen (`--mux`)

```sh
./shell.sh --root arm --mux      # build, flash, boot, then split screen
./shell.sh --mux                 # board already running: only attach
```

`mux.py` opens `/dev/ttyACM0` in exclusive mode (after that, no other
program can open it and steal bytes), waits until the board shows an idle shell prompt (the lean
boot enters the shell directly), sends `mux on`, and draws:

- the **shell** window on the left (about half of the width, full height);
- one window per app on the right, stacked, **appearing automatically**
  when the app opens its channel. Its title shows the channel, process id
  and name; when the app ends it shows the exit code (`[EXIT ...]`) and
  stays visible so you can read the last lines.

| Key | Action |
|---|---|
| typing | goes to the **focused** window (highlighted border): to the shell, or to that app's `getc` |
| `Ctrl-W` or `F2`, or a mouse click on a window | move the focus to the next / clicked window |
| `PgUp` / `PgDn`, or the mouse wheel over a window | scroll that window's own scrollback (up to 500 lines; the title shows `[SCROLL n/max]`; new output stays anchored while scrolled up) |
| `Ctrl-K` | remove the windows of apps that have ended |
| left drag in a window | select text (reverse video); on release it is copied to the clipboard |
| middle or right click on a window | paste the last text copied into that window |
| the terminal's paste (e.g. `Ctrl-Shift-V`) | paste into the focused window |
| `Ctrl-]` | quit: `mux off` is sent, the board keeps running |

**Copy and paste.** A copy goes to the clipboard through the terminal
(OSC 52: kitty, foot, alacritty, wezterm, tmux with `set-clipboard`; xterm
needs `allowWindowOps`) and through `wl-copy`, `xclip` or `xsel` when one
is installed. Pasted text is typed into the window like keys: a line end
becomes RETURN, and it goes 16 bytes at a time (the board's input rings
are 64 bytes). In the shell window each pasted line waits for the prompt
before the next is sent (at most 5 s), so several commands can be pasted
at once. The terminal's paste arrives as a bracketed paste, so pasted
text is never taken for `Ctrl-W`, `Ctrl-K` or `Ctrl-]`. Most terminals
still do their own selection with `Shift` held while dragging.

Example with the two solvers:

```text
rp2350-arm:/# spawn mat-arm.elf mat-riscv.elf
```

Two windows open on the right, `mat-arm.elf` and `mat-riscv.elf`, each showing
only its own progress lines, while the shell on the left stays usable (`ps`,
`kill`, `ls` ...).

### 6.5.6 Using `mux.py`: real Linux terminals (`--pty`)

```sh
./shell.sh --root riscv --pty    # or ./shell.sh --pty to attach
```

Instead of drawing windows, `mux.py` creates Linux **pseudo-terminals**
(PTYs) and keeps running as a bridge between them and the board:

- `/tmp/rp2350-root` (alias `/tmp/rp2350-shell`): the shell, channel 0;
- `/tmp/rp2350-tty1`, `/tmp/rp2350-tty2`, ...: one per app channel, created
  when the board sends the open frame (`--slots N` creates `tty1`..`ttyN` in
  advance, so you can open them before starting the apps).

Open each one in its own terminal window with any serial program, for example
`screen /tmp/rp2350-root` and `screen /tmp/rp2350-tty1`, or just
`cat /tmp/rp2350-tty1` to watch output. What you type in a PTY is sent to the
board as input for that channel. A line `--- [EXIT code] ---` is written
when the app ends. `Ctrl-C` in the window running `mux.py` stops the bridge,
sends `mux off` and removes the `/tmp/rp2350-*` links.

### 6.5.7 Other tools on the same line

- **`term.py`** (`./shell.sh` and `./shell.sh --attach`): a plain terminal for
  plain mode. `Ctrl-]` or `exit` quits.
- **`xfer.py`** (`./shell.sh --push FILE [NAME]`, `--pull NAME [file]`,
  `--cmd "command"`): copies files to and from the SD card's FAT32 with a
  CRC32 check, through shell commands. It needs plain mode.
- **`mux.py --test`**: an automated check of the multiplexer itself (windows
  open and close, keyboard routing, shared memory, `kill`).

**Getting files onto the board without reflashing.** `xfer.py` uses two shell commands of the
board:
- **push:** `rx NAME SIZE`. It sends the file in 64-byte chunks, each with a
  CRC32 and ACK/NAK retry. The board checks a CRC32 of the whole file before
  it writes it to FAT32.
- **pull:** `tx NAME`, the same way back.
- **cmd:** runs one shell command and prints the reply.

The OS keeps running meanwhile: a pushed app can be run with `exec` at once.

| Way | Reflash? | Notes |
|---|---|---|
| `xfer.py push` (`./shell.sh --push FILE [NAME]`) | no | over the serial line; the card stays in the board; at most **128 KB** per file on both boards (`xfer.py`: the board receives into the largest free block of its SRAM pool; running apps can leave less) |
| SD card in a PC card reader | no | partition 1 is ordinary FAT32: copy the files, put the card back, reset the board; no size limit |
| built into the firmware (`./shell.sh --root … --app FILE`, 6.2.1) | yes | the way `hello-arm.elf` … `mat-riscv.elf` get there |

- **Long names.** The board's FAT32 code reads and writes long names (up
  to 63 characters) in the root folder; a name matches in any case, and a
  file can also be named by its 8.3 short name (`HELLO-~1.ELF`). Apps are
  `name-arm.elf` / `name-riscv.elf`, libraries `name-arm.lib` /
  `name-riscv.lib` (`docs/libraries.md`). Wildcards in `rm` match the long
  name and are case-insensitive: `rm *.ELF` also removes `hello-arm.elf`.
- **Not the names of apps built into the image.** At every boot `main.cpp`
  writes the apps built into the image (`--all`, `--apps`, `--app`) again,
  without checking first. A file with one of those names is replaced at the
  next boot. Other names stay, whichever way they got there. By default the
  image seeds the 64 files above, so those names are replaced; with
  `--apps none` no seeded app is replaced.
- **Partition 2 is swap.** It is the 1 GB swap area, not a file system: do
  not format or write it from the PC.
- **One program on the serial port.** `xfer.py` needs the port for itself
  and the board in plain mode: quit `--mux` / `--pty` first.

Only **one** program should have `/dev/ttyACM0` open. `term.py`, `mux.py`
and `xfer.py` open it in exclusive mode, so once one of them has it, the
others (and `screen`, `minicom`...) cannot open it. The other way round is
not protected: if your own serial terminal already has the port open, the
tools still open it but the two programs split the incoming bytes between
them (with `mux.py` this shows as `ERROR: board did not respond`, see
Section 9). Close your terminal first. While `run.sh` or a flash is using the
probe, the serial line is silent.

On the wire, framed mode uses `\x1e<ch>text\x1f` for output,
`\x1eO<ch>pid:name\x1f` to open a window, `\x1eC<ch>...\x1f` to close it and
`\x1eI<ch>...\x1f` for keyboard input to an app.

### 6.5.8 CMSIS-DAP Probe (Raspberry Pi Debug Probe / XV-Link) USB-UART Findings & Fixes

During upstream-board high-speed testing (after the 6.5 MB PSRAM tier
shortened boot from ~40 s to ~6 s on that board), we uncovered and fixed a subtle hardware/driver quirk of the
**XV-Link CMSIS-DAP probe (`0416:5951`)** (the Raspberry Pi Debug Probe works the same way):

1. **1,024-byte UART-RX ring-buffer wrap bug:** The probe's USB-CDC firmware
   buffers incoming UART0 bytes in a 1 KB circular buffer. If the RP2350
   transmits more than 1,024 bytes while `/dev/ttyACMx` is closed (for example,
   during OpenOCD `reset run; shutdown` right before a terminal opens), the
   probe's ring wraps by 1 KB. From that moment on, every `N` new bytes sent by
   the RP2350 push out `N` stale bytes from **1,024 bytes earlier**: boot output
   appears to stop mid-line until you press Enter repeatedly, and `mux.py` times
   out waiting for `mux: ON`.
2. **Why reopening at 115200 does not clear it:** Linux's `cdc_acm` driver
   caches the port's last line coding (`115200 8N1`). Reopening `/dev/ttyACMx`
   at `115200` does **not** send a USB `SET_LINE_CODING` control transfer to the
   probe, so its wrapped 1 KB ring buffer is never reset.
3. **Why unplugging only one USB cable may not reset it:** Because the
   Raspberry Pi Pico 2 and XV-Link share `3.3V`, `GND`, SWD, and UART TX (`GP0` idles
   HIGH at 3.3 V), unplugging only one USB cable can back-power the other MCU
   through its I/O protection diodes, preventing a true power-on reset unless
   both USB cables are disconnected.
4. **Why `/dev/ttyACM0` changes to `ttyACM1`, `ttyACM2`...:** Suspending a
   terminal with **`Ctrl-Z`** (instead of quitting with `Ctrl-C` or `Ctrl-]`)
   leaves the background `T`-state process holding the old device node open, so
   Linux assigns the next number on USB re-enumeration.

**Permanent fixes built into the tools and OS:**

- **Automatic `9600 → 115200` baud bounce on open** (`mux.py`, `term.py`,
  `xfer.py`): forces Linux `cdc_acm` to send two real USB `SET_LINE_CODING`
  control transfers (30 ms apart), which causes XV-Link's CDC firmware to reset
  its internal 1 KB UART ring buffer to **0 bytes lag** immediately — no cable
  unplugging needed.
- **2.0 s `INTERACTIVE_SHELL=ON` startup pause** (`main.cpp`) + no `sleep 1` in
  `shell.sh`: ensures `term.py` / `mux.py` opens the port and completes the
  baud bounce *before* byte #1 of the boot log is sent.
- **Immediate `FATAL:` detection** (`mux.py`): if the board prints a `FATAL:`
  boot error, `mux.py` prints it and exits immediately instead of waiting 600 s.
- **Automatic probe device discovery** (`shell.sh`): resolves
  `/dev/serial/by-id/*Raspberry_Pi_Debug_Probe*` (the probe it flashes with) automatically (or accepts `--dev /dev/ttyACMx` /
  `DEV=...`), so `ttyACM0` → `ttyACM1` renumbering works seamlessly.

**Tip for third-party terminals (`tio`, `minicom`, `screen`):** If an external
serial terminal ever shows stale/lagged output on the XV-Link probe, bounce the
baud rate once before opening it:

```sh
stty -F /dev/ttyACM0 9600 && stty -F /dev/ttyACM0 115200
```

## 6.6 Storage on Pico 2 (no PSRAM, 4 MB Flash)

At `clk_sys = 250 MHz`:

| Bus / Memory | Controller | Clock | Role in this Pico 2 port |
|---|---|---|---|
| **QSPI Flash (4 MB)** | `QMI_M0_TIMING` (set by clocks, divider raised for flash) | ≤50 MHz flash limit enforced by divider | Firmware code (XIP on both roots), embedded seed apps/libs, reserved 1 MB app store at `0x10300000` |
| **PSRAM** | none | — | **No PSRAM on standard Pico 2**; PSRAM QMI bring-up, L2-in-PSRAM, PSRAM heap, library windows and PSRAM swap tier are compiled out (`PICO2_NO_PSRAM=1`) |
| **microSD card** | hardware **SPI0** (`0x40080000`, reset bit 18) | **12 MHz** validated default (`SD_SPI_MHZ`) | FAT32 Partition 1 apps/files + optional 1 GB raw swap Partition 2; pins GPIO16 MISO, GPIO17 CS, GPIO18 SCK, GPIO19 MOSI |

### Swap path

- There is **only one swap tier**: the optional raw microSD Partition 2
  (`type 0x82`), with a 32 KB bitmap (capacity 262,144 × 4 KB slots = 1 GiB; a 1,024 MiB partition yields 262,080 usable slots because the last 256 KB is reserved).
- `TLB_SWAP_TIERED` (the default config) falls back to SD when no PSRAM is
  present. If Partition 2 is absent, `tlb_sd_init()` still succeeds (card
  ready, `sd.ready == 0`) and the OS boots with no swap, limited to the
  resident SRAM arena frames (at least 16; 56/48 when the pool is empty).
- PIO 4-bit SDIO (`--sdio`) is **rejected** on the standard Pico 2 wiring.
- The full upstream benchmark tables (PSRAM QMI 125 MHz, 56 MB/s DMA,
  6.5 MB fast tier, PIO SDIO) are kept in the upstream project and do not
  apply here. `mat-arm`/`mat-riscv` exceed the resident arena frames and page
  through SD swap; `sdbench` measures the SPI0 12 MHz path. The `weact-rp2350`
  profile has 16 MB flash and a 12 MB store at `0x10400000` with data files
  enabled; `pico2` has 4 MB flash and a 1 MB store at `0x10300000`.
- `vtest` tests 1 MiB `new[]`/`delete[]` + 1 MiB `.vram_bss` (the upstream
  test was 16 MiB with PSRAM).

# 7. The OpenOCD Scripts, Explained

All commands use the CMSIS-DAP probe and the RP2350 target script:

```sh
OCD=xpacks/.bin/openocd             # the xPack OpenOCD (package.json)
COMMON='-f interface/cmsis-dap.cfg -c "cmsis-dap vid_pid 0x2e8a 0x000c"
        -c "adapter speed 2000" -c "set FLASHSIZE 0x400000"
        -c "gdb port disabled" -c "telnet port disabled" -c "tcl port disabled"'
```

## 7.1 Rescue reset

```sh
$OCD $COMMON -c "set RESCUE 1" -f target/rp2350.cfg -c "init; shutdown"
```

The RP2350 "rescue" debug reset stops the chip in its boot ROM before any
user code runs. Use it first whenever the board might be running RISC-V or
might have locked up: afterwards the Arm debug ports are reachable again.

## 7.2 Flashing (what `shell.sh` does)

```sh
$OCD $COMMON -c "set USE_CORE { cm0 cm1 }" -c "set USE_SMP 0" \
  -f target/rp2350.cfg -c "init" \
  -c "targets rp2350.cm0; halt; mww 0x40120158 0; mww 0x40018004 0x01000000; mww 0x40018004 0; rp2350.cm1 arp_examine" \
  -c "reset init" -c "program <ELF> verify" -c "reset run" -c "shutdown"
```

Line by line:

| Command | Why |
|---|---|
| `targets rp2350.cm0; halt` | stop Core 0 (Arm) so the chip is quiet |
| `mww 0x40120158 0` | `ARCHSEL = 0`: both sockets Arm at their next reset |
| `mww 0x40018004 0x01000000`, then `0` | pulse `PSM_FRCE_OFF.PROC1`: reset Core 1 so it really becomes Arm |
| `rp2350.cm1 arp_examine` | let OpenOCD find the (now Arm) Core 1 |
| `reset init` | clean reset into a halted state |
| `program <ELF> verify` | write and verify flash (works for both ARM and RISC-V images: the boot ROM reads the image's `IMAGE_DEF` and picks the ISA) |
| `reset run` | boot the new image |

**RISC-V image note:** after `reset run` a RISC-V image takes the Arm debug
ports away, and OpenOCD prints `[rp2350.cm1] DP initialisation failed` and
exits with code 1, **although the image was written, verified and is
running**. `shell.sh` therefore checks for `** Verified OK **` in OpenOCD's
log, not its exit code, and prints the whole log only if verification really
failed.

## 7.3 `run.sh` (self-test with semihosting)

`run.sh` does the same as 7.2 up to `program ... verify`, then `reset init`,
`targets rp2350.cm0`, `arm semihosting enable`, `resume`, and keeps reading
OpenOCD's output until it sees `RESULT:` (or its `TIMEOUT`, default 120 s).
The firmware prints with `aprintf()`, which writes every line to UART0 and,
on Core 0 when a debugger is attached, also to semihosting. At the end it
calls `app_exit()`, which tells the debugger "exit with code 0/1".

## 7.4 Reading the board's state over SWD (without stopping it)

Find addresses in the ELF, then read them with `mdw` while the board runs:

```sh
arm-none-eabi-nm build/arm/rp2350-unix-lite.elf | grep -E "s_pass|s_fail|g_guest_switches"
#   2003e4d0 b _ZL6s_fail      2003e4d4 b _ZL6s_pass   (addresses change per build)
$OCD $COMMON -c "set USE_CORE { cm0 }" -c "set USE_SMP 0" -f target/rp2350.cfg \
  -c "init" -c "mdw 0x2003e4d0 2" -c "shutdown"
#   0x2003e4d0: 00000000 00000047      -> 0 fail, 71 pass (14 built-in apps, before steps 3-5)
```

Other useful reads:

| Address | What |
|---|---|
| `0x4012015C` | `ARCHSEL_STATUS` (`0` = both Arm, `2` = Core 1 RISC-V) |
| `0x40070024`, `0x40070028`, `0x40070030` | UART0 baud divisors and control (115200 at 250 MHz: `IBRD = 135`, `FBRD = 41`, `CR = 0x301`) |
| `0xE000E010` (on `cm0` or `cm1`) | that core's SysTick: `0x10007` = enabled and ticking |
| `os::rtos::scheduler::current_thread_` | which thread each core runs (compare with `os_idle_thread_core`) |
| `os::rtos::scheduler::cpu_online_mask_` | which cores are in scheduling |

Halting a core (`halt; reg pc; resume`) shows exactly where it is; map the
address with `arm-none-eabi-addr2line -f -C -e <ELF> <pc>`.

## 7.5 Limits of this OpenOCD with RISC-V

The xPack OpenOCD in this setup cannot reach the Hazard3 debug module over
the Arm debug port (its RISC-V target rejects `-dap`), and Arm memory reads
fail while the cores run RISC-V. So on the RISC-V root: flash with 7.2,
judge results on the UART. The Raspberry Pi build of OpenOCD
(`~/.pico-sdk/openocd`, `target/rp2350-riscv.cfg`) can debug the Hazard3
cores, as the `micro-os-plus-iii-riscv` board tests do.

# 8. Writing Apps for the Virtual Environment

## 8.1 What an app is

**Every app is an `.ELF` file**: the compiler's relocatable object (`gcc
-r`), placed and linked by the OS at `exec` (SCL's `scl::reloc`, with its
ARM and RISC-V relocation appliers). It is written as a normal C program
(`main (argc, argv)`, `printf`) with libunix, or in C++. The same source
builds for both ISAs (`name-arm.elf`, `name-riscv.elf`), and **the same file runs
on both roots**: on one root natively, on the other as a guest on Core 1.
The OS decides by the file (the ELF `e_machine`); your app does not have
to know. The return value of `main` becomes the exit code shown by `ps`,
`wait` and `kill`. Step by step: `docs/new_app.md`; the design:
`docs/cpp_apps_design.md`; the four ARM/RISC-V cases and the limits:
`docs/elf_combinations.md`.

Underneath, libunix's start code defines the entry the loader looks for,

```c
int app_entry (const unix_api_t* sys, uint32_t arg);
```

keeps `sys` (the system-call table, Section 8.3) for libunix's functions,
and calls `main` with the argument block `arg` points to (`unix_args_t`,
from `exec NAME args`).

## 8.2 The rules (both ISAs)

- **Global and static variables are fine:** `.data` and `.bss` are placed
  in the app's block of the 24 KB SRAM cache-globals region.
- **No C library** from the toolchain linked in: libunix gives `printf`,
  the string functions and the calls into the OS (`new_app.md` §4). All of
  newlib is available as a library instead (`libc-arm.lib`,
  `libc-riscv.lib`, `docs/libraries.md`).
- **Memory:** heap and stacks must fit in the SRAM pool's largest free
  block (160 KB ARM / 128 KB RISC-V); globals go to the 24 KB SRAM
  cache-globals region (`new_app.md` §7).
- **Stack:** 8 KB default for the app's main thread, 2 KB for the second
  thread of a native app, unless it declares other sizes with
  `UNIX_APP_NEEDS` (`mat-arm`/`mat-riscv` declare 16 KB; `new_app.md` §13).
  Bigger data goes to VRAM, not the stack.
- **Float:** Arm apps have the hardware FPU (single precision,
  `-mfloat-abi=hard -mfpu=fpv5-sp-d16`). **Hazard3 has no FPU**: a RISC-V app
  is linked with `-lgcc`, which adds the software float routines; libunix's
  `printf` (with `%f`) needs them, so every RISC-V app that prints carries
  them (about 7 KB placed).
- **Code** runs only from flash: apps and their libraries stream into the
  flash app store at `exec`; big data goes to VMEM (§8.10).
- **File names** for `sys_write_file` / `sys_read_file` are file names
  (`"hello.log"`, long names too). An 11-character name without a dot is
  the padded 8.3 form, which older apps use: `"hello-arm   LOG"` is
  `HELLO.LOG`.
- **Long loops must check `sys_should_stop()`** so `kill` and `Ctrl-C` can
  stop them, and should call `usleep()` or `sched_yield()` now and then
  (guest apps share Core 1 cooperatively).

## 8.3 The system calls (`unix_abi.h`)

| Group | Calls | Notes |
|---|---|---|
| Terminal | `puts`, `put_hex(prefix, v)`, `put_dec(prefix, v)`, `getc()` (blocking, `-1` on kill), `getc_nonblock()` | the first use opens the app's own window |
| Virtual memory | `mmap(addr, len, prot, flags)`, `munmap`, `mprotect`, `vmalloc(bytes)`, `vfree` | private space `0x60000000`–`0x61EFFFFF`; flags `U_MAP_ANON` plus `U_MAP_FIXED` with an address, or address `NULL` to let the OS choose |
| Shared memory | `shm_open(name, bytes, U_SHM_CREAT)`, `shm_close`, `shm_unlink` | global window `0x61F00000`–`0x61FFFFFF` (1 MB), same address in every app |
| Atomics | `atomic_add(addr, delta)` | correct between Arm and RISC-V apps; use it for counters in shared memory |
| Block copy | `vread(va, dst, len)`, `vwrite(va, src, len)` | copy a whole block between VRAM and a stack buffer in **one** call; returns 0 on success (Section 8.4) |
| Files | `write_file(name83, data, len)`, `read_file(name83, dst, max, &got)` | FAT32 partition 1 |
| Files and pipes | `call(op, a, b, c)`: open, close, read, write, lseek, pipe, unlink, size, madvise | descriptors shared by native and guest apps, 8 per process; 0 and 1 are the terminal unless the shell gave a file or a pipe; a negative result is `-errno`. libunix has them as `open`, `read`, ... |
| Identity | `getpid`, `getcpu`, `getasid`, `cycles` | `getcpu` tells which core runs you now |
| Threads | `thread_create(fn, arg)` (returns 1), `thread_join(1)` | one extra thread per app, **native apps only**; a guest app gets `-1` |
| Time / control | `sleep_ms`, `yield`, `should_stop` | |

## 8.4 How the virtual memory works for your app

Your app sees 27 MB of private memory, but the chip has only 520 KB of
SRAM. The OS makes the window `0x60000000`–`0x61FFFFFF` **untouchable** in
hardware (an MPU region on Cortex-M33, a PMP region on Hazard3). Every
load or store your app makes there **traps**; the OS decodes the faulting
instruction, finds (or creates) the page through a 2-level page table and a
per-core software TLB, brings it into one of the resident SRAM arena frames
(paging older pages out to the SD card if needed), performs the load or store, and resumes
your app after that instruction. You write ordinary C:

```c
uint32_t* a = sys->mmap ((void*)0x60000000u, 4u << 20, U_PROT_RW,
                         U_MAP_ANON | U_MAP_FIXED);
a[0] = 42;            /* trapped, emulated, written to a virtual page */
```

Each such access costs about **2.1 µs** when the page is resident, and about
**2.3 ms** when it must come back from the SD card (measured, `mmu/docs/TLB-SMMU.md`
§1.1 in the old `mmu` tree). So VRAM is for **big data**, not for hot loop variables (keep those in
registers or on the stack).

For big data that is worked on in blocks (matrices, images), use
**`sys->vread()` / `sys->vwrite()`**: one call copies a whole block (for
example 4 KB) between VRAM and a buffer on your stack, at the cost of a
single page lookup per page instead of one trap per value. Then compute on
the stack buffer at full CPU speed and write it back. The two solver apps in
Section 8.9 work this way.

Native apps are trapped by the root's own MMU library on whichever core they
run. Guest apps are trapped by the guest supervisor on Core 1, which sends the
access to `guest-proxy` on Core 0 through the mailbox; the result is the same
memory, the same ASID and the same swap.

## 8.5 A complete app, built for both ISAs

`docs/new_app.md` goes through this step by step, with four example apps in
`tests/rp2350-unix-mixt/`, each with its own source and `Makefile`:

| Folder | Apps | Shows |
|---|---|---|
| `oper/` | `oper-arm.elf`, `oper-riscv.elf` | the smallest app (C++): `add()` / `prod()` templates, ARM hard float vs RISC-V soft float |
| `tpc/` | `tpc-arm.elf`, `tpc-riscv.elf` | two threads of one process, a mailbox in `mmap` memory |
| `tpc-split/` | `tsnd-arm.elf`, `trcv-arm.elf`, `tsnd-riscv.elf`, `trcv-riscv.elf` | two apps, any ISA pair, two mailboxes in named shared memory |
| `calc/` | `calc-arm.elf` | ARM build only: a C program with `main` and `printf` (libunix); an FPU sum over 8 MB of virtual memory |
| `cppdemo/`, `cppeh/` | `cppdemo-arm.elf`, `cppeh-arm.elf` | ARM C++ with a runtime: global objects, `new` / `delete`; exceptions and RTTI (both roots) |
| `libs/` | 13 seeded `.lib` fixtures per ISA and 8 test apps per ISA (`sa`, `sb`, `sh-cppsh`, `cb`, `shx`, `myl`, `pc`, `alt`) | shared libraries and multi-library linking into the flash app store (`docs/libraries.md`) |
| `bigcpp/` | `bigcpp-{arm,riscv}.elf`, `bcsha`/`bclz`/`bcmath-{arm,riscv}.lib` | a C++ app with three shared C++ libraries: an interpreter, 2 MB of records and 256 KB of text in VMEM, SHA-256, LZ77, FFT, LU; also builds on host Linux (`docs/big_code_and_data.md`) |

In short: copy a folder, rename the source and the names in the Makefile,
run `make` there (it uses the compilers in `xpacks/.bin`, libunix and
the flags of `elf-app.mk`), then `./shell.sh --push myapp-arm.elf` and
`exec myapp-arm.elf`. See `new_app.md`.

## 8.6 What the linker scripts do

- **`apps/app_elf.ld`** (both ISAs, with `-r`): merges the many sections
  of a C/C++ object into a few, so the loader's section limit holds; puts
  RISC-V's small-data sections (`.sdata`, `.sbss`, `.srodata`) with the
  others (apps do not own `gp`) and drops `.eh_frame`. The output stays
  relocatable: the loader places it and applies its relocations.
- **`apps/app_elf_eh.ld`**: the same, but keeps `.eh_frame`, for RISC-V
  code built with exceptions (its DWARF frame tables, registered by
  crtbegin at start).

## 8.7 Native and guest: what changes for your app

| | Native app | Guest app |
|---|---|---|
| Runs on | either core, moves between them | Core 1 only |
| Scheduling | µOS++ threads, preemptive | guest supervisor, cooperative round-robin (up to `guest_max_tasks` guest apps, 3) |
| `thread_create` | works (1 extra thread) | returns `-1` |
| C++ runtime (constructors, `new`, exceptions) | from the root's OS (both ISAs) | ARM guests: from `arm_sup`; RISC-V guests: from `rv_sup` |
| Heap | grows from the SRAM pool (no PSRAM heap area on Pico 2) | fixed: what the app declares (4 KB default) |
| VRAM access | trapped locally | trapped on Core 1, served by `guest-proxy` on Core 0 (slower) |
| Everything else | identical | identical |

Write long-running guest loops so they sleep or yield regularly, otherwise
other guest apps on Core 1 wait.

## 8.8 Talking between Arm and RISC-V apps

Both ISAs see the shared window at the same address. A minimal pattern
(see `apps/prod.c`, `apps/cons.c`, `apps/ipc_ring.h`):

```c
volatile uint32_t* shm = (volatile uint32_t*)sys->shm_open ("ipc0", 4096u, U_SHM_CREAT);
/* producer */  shm[1] = value;  sys->atomic_add (&shm[0], 1u);
/* consumer */  while (shm[0] == seen) sys->sleep_ms (5u);  seen = shm[0];
```

Use `atomic_add` for anything both sides update. Plain loads and stores are
fine for data that only one side writes.

## 8.9 Example: two 1000x1000 float solvers running together

`mat-arm.elf` and `mat-riscv.elf` are two real number-crunching apps. Each one
solves a system of **1000 linear equations in 1000 unknowns**, single
precision `float`, with the matrix in the app's virtual memory (far bigger
than the chip's SRAM, so it pages to the SD card). They are meant to run **at
the same time**, one Arm and one RISC-V, each in its own window:

```sh
./shell.sh --root arm --mux        # or: --root riscv --mux
# rp2350-arm:/# spawn mat-arm.elf mat-riscv.elf
```

On the ARM root, `mat-arm` is native and `mat-riscv` runs on Core 1 as a
guest; on the RISC-V root it is the other way round. `kill <pid>` stops
either one cleanly (both check `should_stop()`). Both call `sys->yield()`
after every tile or row: guest apps share Core 1 **cooperatively**, so
without it a guest solver would keep Core 1 to itself and a second guest app
(for example `spawn mat-riscv.elf mat-riscv.elf` on the ARM root) would only start
when the first one ends. Native apps do not need it (µOS++ switches them on
its own), but the same binary is a guest on the other root.

**The system.** Both apps build the same matrix, the one used by the
300x300 solver of `mmu/tlb_smmu/tests/rp2350-smp-demo` (Stage 6, wider tree), scaled to 1000x1000:

- off-diagonal value `a(r,c)`: a pseudo-random number in [-5, +5],
  computed from a hash of `r` and `c` (no table needed);
- diagonal value `a(r,r)`: the sum of `|a(r,c)|` over the rest of row `r`,
  plus 5. This makes the matrix strongly diagonally dominant, so both
  methods below are numerically safe;
- the answer is known in advance: `x_true(i) = 1 + 0.01 * ((i mod 200) - 100)`;
- `b = A x_true`, so at the end each app compares its `x` with `x_true` and
  prints the largest difference. **PASS** means it is below `1e-3`.

**`mat-arm.elf`: block LU, hardware FPU** (`solver/mat_arm.c`; 9,240 B, 5,504 B placed)

- The matrix is cut into 40 x 40 **tiles** of 25 x 25 floats (2,500 B). Each
  tile sits in its own 4 KB virtual page: 1,600 pages = 6.4 MB, plus one page
  for `b` and one for `x`.
- Four tiles at a time live on the app's 16 KB stack
  (`UNIX_APP_NEEDS(.stack = 16384)`). Every tile is fetched with one `vread`,
  computed at full FPU speed, and stored back with one `vwrite`.
- Step `k` (39 steps): factor the diagonal tile `A(k,k)` (LU with partial
  pivoting); for every tile below it compute `M = A(i,k) A(k,k)^-1`; then
  update the rest of the row, `A(i,j) -= M A(k,j)`, and `b(i) -= M b(k)`.
- Then block back-substitution gives `x`.
- Window output: a header, `build rows 250 ... 1000 / 1000`,
  `eliminate step 1 ... 39 / 39`, then
  `done: x[0]=... max|x-x_true|=...  PASS`.
- On the upstream PSRAM board this ran in **23.63 s** solo with the PSRAM
  fast swap tier (`max|x-x_true| = 4.768e-06 PASS`). On standard Pico 2 there
  is no PSRAM fast tier, so the 6.4 MB working set pages through the raw SD
  swap partition and is much slower; the same accuracy check applies.

**`mat-riscv.elf`: iterative SOR with under-relaxation, software float**
(`solver/mat_rv.c`; 29,904 B, 10,920 B placed, much of it libgcc's float code)

- Each matrix row is in its own 4 KB virtual page: 1,000 floats, then
  `b(i)`. 1,000 pages = 4 MB.
- The solution `x` (4 KB) and one row (4 KB) live on the 16 KB stack
  (`UNIX_APP_NEEDS(.stack = 16384)`).
- One **sweep** goes through all 1,000 rows. Each row is fetched with one
  `vread`, then

  `x(i) = x(i) + 0.8 * (b(i) - sum_j a(i,j) x(j)) / a(i,i)`

  using the newest `x` values (successive over-relaxation with `omega = 0.8`,
  that is under-relaxation).
- It stops when no `x(i)` changes by more than `1e-5` in a sweep, or after at
  most **500 sweeps**. For this matrix a few dozen at most are expected.
- Window output: a header, `build rows ... / 1000`, one
  `sweep N  max|dx|=...` line per sweep, then
  `done: sweeps=N x[0]=... max|x-x_true|=...  PASS`.

**Portable C/C++ solvers (`smp_mat_clean` and `smp_mat_cpp`).** These solve
the same 1000x1000 system with N=1000, B=40 (25 blocks). On the native root
they run two µOS++ threads (main + worker); as a guest `sys_thread_create()`
returns `-1`, so they print `no worker thread: single-thread mode` and do all
row blocks on one task. In that single-thread mode they print progress after
each finished row block:

```text
[SMP-MAT] eliminate block 1 / 24 row 1 / 24
[SMP-MAT] eliminate block 1 / 24 row 2 / 24
...
```

On RISC-V (native or guest) every float operation is software float (no
FPU), and a guest's tile reads/writes are synchronous RPCs to Core 0's
`guest-proxy`. In a mixed ARM-native + RISC-V-guest run the ARM app can
therefore finish elimination before the RISC-V `eliminate block 1 / 24`
line appears; the per-row lines still show the guest solver making progress
during that first (heaviest) block, and it speeds up once the native app
exits and the proxy gets all of Core 0. The full solver output ends with
`[SMP-MAT] done: x[0]=... max|x-x_true|=... PASS` and `0 check(s) failed`.
The same sources build on Linux with `cc`/`g++ -O2 -pthread` (no
`UNIX_APP_NEEDS` and no per-row lines in the two-thread Linux run).

**Where they are built, and how they get onto the SD card.**

1. The sources are in `tests/rp2350-unix-mixt/solver/`
   (`mat_arm.c`, `mat_rv.c`, `smp_mat_cpp.cpp` and the shared
   `mat_common.h`: matrix generator, `fabs`, number printing).
2. Building a root (`shell.sh` does it; the rules are in
   `cmake/guest-apps.cmake`, `app_elf()`) compiles each with libunix into a
   relocatable `.ELF`:
   - ARM root: `build/arm/apps/mat_arm.ELF`, `mat_rv.ELF`,
     `smp_mat_cpp_arm.ELF`, `smp_mat_cpp_rv.ELF`;
   - RISC-V root: `build/riscv/apps/mat_arm.ELF`, `mat_rv.ELF`,
     `smp_mat_cpp_arm.ELF`, `smp_mat_cpp_rv.ELF` (the same files).
3. `cmake/seed-apps.py` turns every app `.ELF` into a C byte array in
   `build/arm/gen/seed_apps.h` (`build/riscv/gen/seed_apps_rv.h` for the
   RISC-V root), with the table `g_seed_apps[]` that names them
   (`"mat-arm.elf"`, `"mat-riscv.elf"`, ...).
4. `main.cpp` includes that header, so the apps become part of the firmware
   image, and `shell.sh` writes that image into the RP2350's **QSPI flash**
   with OpenOCD.
5. When they are built in (`--all`, or `--apps` naming them), `main.cpp`
   copies them at every boot from flash onto the **FAT32 partition of the
   SD card** as `/mat-arm.elf` and `/mat-riscv.elf` (two of the install
   checks of the self-test). `spawn` and `exec` read apps from the SD card and
   link them into the flash app store (Section 8.10).

The solvers are seeded by default (`APPS=all`, 6.2.1). A new app can be built in
from source (one entry in `BUILTIN_APPS` of `cmake/guest-apps.cmake`), added
prebuilt with `--app FILE.ELF`, or simply copied to a running board with
`./shell.sh --push FILE.ELF`. `main.cpp` needs no change.

## 8.10 Code runs from flash; data in VMEM

App files (`.elf`) and libraries (`.lib`) are kept on the SD card. At the
first `exec` the OS stream-links the app and the libraries it imports into
the flash app store (1 MB on `pico2`, 12 MB on WeAct) and runs them there
(XIP); globals go to the 24 KB SRAM cache-globals region, heap and stack to
the SRAM pool. Later runs start from the flash copy. A second instance of a
running app gets its own copy; copies that are not running are dropped,
oldest first, when the store needs room. An app that cannot be placed in
flash is refused with the reason (`exec: cannot run 'X' from flash: ...`).
There is no RAM loader, no code paging and no overlays. Big data goes to
VMEM (SRAM frames, then the SD swap partition), worked on in blocks with
`sys_vread` / `sys_vwrite`. The `bigcpp` test and its Pico 2 benchmarks:
`docs/big_code_and_data.md`.

# 9. Troubleshooting

| Symptom | Likely cause | What to do |
|---|---|---|
| `cmake --preset`: `... is missing: run scripts/clone-deps.sh first.` | µOS++ not fetched yet | run `scripts/clone-deps.sh` |
| `cmake --preset`: `xpacks/.bin/... is missing` or `The compiler is ..., not the xPack` | tools not installed, or an old build folder | run `xpm install`, then `cmake --fresh --preset <root>` |
| `shell.sh` stops right after "Flashing..." (older versions) | RISC-V image: OpenOCD exit code 1 after `reset run` | fixed: `shell.sh` now checks `Verified OK` |
| `--mux`: `ERROR: board did not respond` | your own serial terminal is also open on `/dev/ttyACM0` | close it and retry; `mux.py` waits up to 600 s for the idle prompt |
| Nothing on `/dev/ttyACM0` during `run.sh` | the probe is busy with OpenOCD | expected; read `run.log` or `s_pass`/`s_fail` over SWD |
| `run.sh` ends without `RESULT:` | the shell finished on Core 1 | read `s_fail`/`s_pass` over SWD (7.4) |
| OpenOCD cannot flash after a RISC-V run | Arm debug ports unavailable | rescue reset (7.1), then flash |
| RISC-V root hangs at SD initialisation | Hazard3 cycle counter stopped (`mcountinhibit`) | fixed in the RISC-V port (cleared on both harts) |
| `tlb_sd_init failed (rc=-10)` or `(rc=-11)` at boot, after a flash or a reset | the reset came in the middle of a card transfer: the card still sent a read or was busy with a write | fixed in `backend_sdcard.cpp`: the start ends it (CMD12), waits until the card is free and tries up to 8 times |
| `exec: '...' is not an .ELF app` | a file that is not an ELF relocatable object | rebuild it with `elf-app.mk` (`new_app.md`) |
| `exec: all 16 process descriptors busy (use 'ps' / 'kill')` | 3 apps already running (`max_procs = 3`; the message names `MAX_PROC_SLOTS`) | `ps`, then `kill` |
| `exec: cannot run 'X' from flash: no SRAM pool block` | the SRAM pool is too full for this app | `ps`, then `kill`; or declare smaller needs (`new_app.md` §13) |
| An app's thread call returns `-1` | it runs as a guest | threads exist only for native apps |
| `--sdio` rejected | standard Pico 2 has external microSD on SPI0 GPIO16-19 only | use default `--spi`/SPI0; enable 1-bit SPI0 adapter wiring |
| UART output lags by ~1 KB or stops mid-line until Enter is pressed | XV-Link (`0416:5951`) internal 1 KB CDC-ACM ring buffer overflowed while `/dev/ttyACMx` was closed (Section 6.5.8) | fixed automatically in `mux.py`, `term.py`, and `xfer.py` (`9600 -> 115200` `SET_LINE_CODING` bounce on open + 2 s startup pause in `main.cpp`); for external tools like `tio`, run `stty -F /dev/ttyACMx 9600 && stty -F /dev/ttyACMx 115200` |
| `/dev/ttyACM0` changed to `ttyACM1`/`ttyACM2` after replug | previous terminal suspended (`Ctrl-Z`) or USB re-enumerated (Section 6.5.8) | quit terminals with `Ctrl-C`/`Ctrl-]` (never `Ctrl-Z`); `shell.sh` finds the new name via `/dev/serial/by-id/*Raspberry_Pi_Debug_Probe*` |
| App prints `cpu=0` only | light app, or Core 1 is a guest right now | `arch` shows whether Core 1 is online |

# 10. Where Everything Is

For the detailed per-file component map and configure/build pipeline, see
[`code_organization_and_build.md`](code_organization_and_build.md).

| Path | What |
|---|---|
| `tests/rp2350-unix-lite/main.cpp` | **the OS** (both roots) |
| `tests/rp2350-unix-lite/unix_abi.h` | the app ABI |
| `tests/rp2350-unix-lite/apps/`, `apps_rv/` | Arm and RISC-V apps + linker scripts |
| `tests/rp2350-unix-mixt/solver/` | the two 1000x1000 float solver apps (`mat-arm.elf`, `mat-riscv.elf`), the portable C/C++ two-thread parallel block solvers (`smp_mat_clean.c`, `smp_mat_cpp.cpp`, `smp_mat_clean_arm/rv.elf`, `smp_mat_cpp_arm/rv.elf`) |
| `tests/rp2350-unix-lite/rv_sup/` | RISC-V guest supervisor (`rv_bridge.h` = mailbox) |
| `tests/rp2350-unix-mixt/arm_sup/` | Arm guest supervisor |
| `tests/rp2350-unix-mixt/shared/guest_bridge.h` | mailbox layout used by `arm_sup` |
| `CMakeLists.txt`, `CMakePresets.json` | the CMake build: options, the OS image, presets `arm` / `riscv` / `weact-arm` / `weact-riscv` |
| `cmake/` | toolchain files, `board-rp2350-arm.cmake` / `board-rp2350-riscv.cmake`, `guest-apps.cmake`, `seed-apps.py` |
| `package.json`, `xpacks/.bin/` | the pinned xPack tools (`xpm install`; `xpacks/` not in git) |
| `scripts/clone-deps.sh`, `patches/micro-os-plus-iii/` | fetching µOS++; its former patches (history) |
| `build/xpacks/@micro-os-plus/` | the µOS++ clones (not in git) |
| `tests/rp2350-unix-lite/unix.ld`, `tests/rp2350-unix-mixt/root-rv/unix_rv.ld` | memory maps of the ARM and RISC-V roots |
| `tests/rp2350-unix-mixt/root-rv/include/` | the RISC-V root's `os-app-config.h` |
| `shell.sh`; `tests/rp2350-unix-mixt/mux.py`, `xfer.py`, `term.py` | host tools |
| `run.sh` (original tree only, see 6.3) | automated ARM-root self-test |
| `tlb_smmu/src/ports/rp2350_uos_smp.cpp`, `rp2350_uos_smp_rv.cpp` | `libtlb_smmu` ports for the two roots (`TLB_SWAP_TIERED` falls back to SD without PSRAM; `TLB_SWAP_SDCARD`; `TLB_SWAP_PSRAM` disabled on Pico 2) |
| `tlb_smmu/src/backends/backend_tiered.c` | 2-tier swap backend for PSRAM boards; on Pico 2 no PSRAM is present, so SD swap is used directly |
| `tlb_smmu/src/backends/backend_sdcard.cpp`, `backend_sdio_pio.cpp` | microSD backends: `SPI0` (25–12 MHz; 12 MHz default/validated on Pico 2) and native RP2350 `PIO0` 4-bit SDIO (25–12 MHz; upstream, rejected on Pico 2 standard wiring) |
| µOS++ `src/rtos/os-core.cpp`, `os-thread.cpp`, `include/cmsis-plus/rtos/os-sched.h` (in `build/xpacks/@micro-os-plus/micro-os-plus-iii/`) | `cpu_online()` hot-plug and wake placement (once patches 0001 and 0002, `patches/micro-os-plus-iii/merged/`) |
| `mmu/docs/TLB-SMMU.md` (wider tree) | the MMU library in depth (§8.6 hetero, §8.7 two roots) |
