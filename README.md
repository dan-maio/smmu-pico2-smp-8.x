---
title: "Pico 2 / WeAct RP2350 no-PSRAM port: code in flash, big data in VMEM"
subtitle: "How it is built, flashed and tested: xpm tools, µOS++ IIIe SMP, CMake profiles, the Flash app store and libraries from the SD card"
date: "22 December 2026"
---

> **Board profiles note:** This tree builds two no-PSRAM profiles from the same source and the selected JSON: **`pico2`** (default; standard Raspberry Pi Pico 2, RP2350A, 520 KB SRAM, 4 MB QSPI Flash, UART0 GPIO0/1, LED GPIO25, `os_config.json`) and **`weact-rp2350`** (WeAct RP2350B, 520 KB SRAM, 16 MB QSPI Flash, UART0 GPIO0/1, LED GPIO25, `os_config-weact-rp2350.json`). Both use microSD on **SPI0 GPIO16-19 (12 MHz)**; PSRAM-dependent features (PSRAM app area, PSRAM fast swap tier, PSRAM heap, PSRAM library windows) are **disabled** by `PICO2_NO_PSRAM=1`. Both profiles enable the **streamed flash app cache** (SCL patch 0007; code/exports in flash XIP, globals in the 24 KB SRAM cache-globals region) and the **FK_LIBFILE `.lib` cache**; `weact-rp2350` also enables **flash data files** (`flash put`, `sys_flash_map`/`mmap`) in its 12 MB app store at `0x10400000`, while `pico2` keeps data files disabled and uses its 1 MB app store at `0x10300000` for app/unit/libfile entries. Both have a **32 MB VRAM window** with **48 SRAM 2 KB page tables (96 KB)**, SHM at `0x61F00000` (1 MB) and the 4 MB fixed shared-library data window at `0x61B00000`–`0x61EFFFFF`. Both share one SRAM arena between TLB frames and the process pool with a 64 KB TLB floor (`frames_min_kb=64`). Unless stated otherwise, numbers below are the `pico2` profile: `max_procs = 3`, defaults 8 KB main stack / 4 KB heap / 2 KB thread stack, SRAM configured pools 160 KB ARM / 128 KB RISC-V, TLB/pool arena 224 KB ARM / 192 KB RISC-V (56 / 48 × 4 KB frames when the pool is empty), 64 seeded files (`APPS=all`; `--all` adds `bigcpp` and its libraries, `guard` and `files`: 76). The `weact-rp2350` profile has `max_procs = 5`, defaults 12/6/3 KB, `uos_threads_per_proc = 2`, SRAM configured pools 160 KB ARM / 128 KB RISC-V, TLB/pool arena 224 KB ARM / 192 KB RISC-V (56 / 48 × 4 KB frames when the pool is empty), 16 MB Flash, and a 12 MB app store at `0x10400000`; 64 seeded files (`APPS=all`; `--all` adds `bigcpp` and its libraries, `guard` and `files`: 76). Default 64-seed image ends (measured before 25 December 2026): `pico2` ARM `0x100fd9d0`, RISC-V `0x101106b8`; `weact-rp2350` ARM `0x100fe4d0`, RISC-V `0x10111228`; the `--all` (76-seeded-file) build ends at `0x1013b4c8` (pico2 ARM) / `0x1014daf0` (pico2 RISC-V); `rv_sup_xip` is in a 64 KB slot at `0x102F0000`. See [`README-PICO2.md`](README-PICO2.md) for the full profile summary. Build with `cmake --preset weact-arm` / `weact-riscv` or `./shell.sh --board weact-rp2350 --root arm|riscv`.


# Pico 2 (no PSRAM, 4 MB Flash) port

This copy is adapted for a standard Raspberry Pi Pico 2 (RP2350A, 4 MB
Flash, no PSRAM, microSD on SPI0 GPIO16-19). See [`README-PICO2.md`](README-PICO2.md)
for the port details, wiring, build/flash commands, memory limits and
changed files. The documentation below is updated for this Pico 2 target;
upstream PSRAM-only design notes are marked where they remain for reference.

---


> **This tree, mmu-pico2-smp-8.x (30 December 2026):** the same
> project on µOS++ 8.1, the `smp-development-8.1` branches of the kernel
> and the ports. `scripts/clone-deps.sh` applies the local patches in
> `patches/` that µOS++ does not hold yet; those it holds are in the
> `merged/` folders, as history. What changed and why: `patches.md`, first
> section. The CMake configure runs `clone-deps.sh`, so the patches are
> applied at each build. Notes marked "history" describe mmu-pico2's
> setup (the `smp` branches, patches upstream), no longer used here.

# 1. What this is

`micro-os-tlb-smmu-elf-opt` is the branch of `micro-os-tlb-smmu-elf` for
variable-size process slots, `.ELF` apps and shared libraries, ported to the Pico 2 / WeAct no-PSRAM targets. On this
standard Raspberry Pi Pico 2 port there is **no PSRAM** and **4 MB of QSPI
Flash**: the upstream PSRAM app area, PSRAM swap tier, PSRAM heap and
PSRAM library windows are disabled (`PICO2_NO_PSRAM=1`), but the **streamed
flash app cache** (SCL patch 0007, code in flash XIP, globals in 24 KB SRAM
cache) and `.unix_share` fixed-VA shared libraries work without PSRAM.
Code and libraries run only from flash: `.elf` and `.lib` files stay on
the SD card until `exec` links them into the flash app store, and big data
lives in VMEM. There is no RAM loader, no code paging and no overlays
([`docs/big_code_and_data.md`](docs/big_code_and_data.md)).
The VRAM window is **32 MB** (`0x60000000`–`0x61FFFFFF`, with SHM at
`0x61F00000`–`0x61FFFFFF` and the 4 MB fixed shared-library window at
`0x61B00000`–`0x61EFFFFF`) with 48 SRAM 2 KB tables (96 KB), a shared SRAM
arena of 224 KB ARM / 192 KB RISC-V with a 64 KB TLB floor (56 / 48 frames
when the pool is empty) and a **1 GB microSD cold-swap partition** (optional).
Up to **3 apps** run at once (`max_procs = 3`, a cap on dynamic admission), each
taking what it needs (heap and stacks; globals in the 24 KB SRAM cache region, code in its flash extent)
from an **SRAM pool** (160 KB on ARM, 128 KB on RISC-V); an app may declare
its needs with `UNIX_APP_NEEDS` (`docs/new_app.md` §13.1). **Shared libraries** (`.lib` files
found by symbol at `exec`, `docs/libraries.md`) work without PSRAM: the
app and its needed libraries are streamed into a flash extent (cached app
globals live in the 24 KB SRAM region); `.unix_share` libraries map fixed VAs in the
4 MB shared-library data window. The **µOS++ API** for native ARM apps and
the build settings in **`os_config.json`** (Section 6.6) are also available.
The `pico2` 1 MB flash app store at `0x10300000` holds the streamed app
cache, `.lib` cache and shared units with data files disabled; `weact-rp2350`
uses a 12 MB store at `0x10400000` with data files enabled. The flash-safe
writer remains in the tree for store operations and diagnostics.
**Every app is an `.ELF`**: an ELF relocatable object, a normal C or C++
program with `main (argc, argv)` and `printf` (libunix), placed and linked
at `exec` by SCL's `scl::reloc`. ARM and RISC-V apps run on both roots:
natively when the app is of the root's ISA, else as a guest on Core 1. C++
apps of both ISAs (globals, `new`/`delete`, exceptions, RTTI) run on both
roots: the C++ runtime is in each root's kernel for native apps, in
`arm_sup` for ARM guests and in `rv_sup` for RISC-V guests
(`docs/cpp_apps_design.md`, `docs/elf_combinations.md`). The shared-library
fixtures and test apps from `tests/rp2350-unix-mixt/libs` are built for
both ISAs by CMake.
It is a self-contained, portable copy of **RP2350-UnixMixt**, the OS of
`mmu/tlb_smmu/tests/rp2350-unix-mixt` in the original tree. It runs on µOS++ IIIe SMP with
the software MMU library `libtlb_smmu`, and is built with CMake. One set of
sources gives two firmware images, called *roots*:

| Root   | CMake preset | Kernel cores  | Core 1 for apps of the other ISA  | Image |
|--------|--------------|---------------|-----------------------------------|-------|
| ARM    | `arm`        | 2x Cortex-M33 | Hazard3, for RISC-V apps (`rv_sup`) | `build/arm/rp2350-unix-lite.elf` |
| RISC-V | `riscv`      | 2x Hazard3    | Cortex-M33, for Arm apps (`arm_sup`) | `build/riscv/rp2350-unix-mixt-rv.elf` |

Each image always carries the guest supervisor for the other ISA. It also
carries the seeded test files, which it writes to the SD card at every boot.
The default `APPS=all` seeds 64 files (Section 7.7):
- 14 built-in apps: `hello`, `vmem`, `smp`, `prod`, `cons`, `quiet`, `case`
  for both ISAs;
- `mat-arm.elf` and `mat-riscv.elf` (1000x1000 solvers; 16 KB stack), plus
  the portable C `smp_mat_clean_arm.elf` / `smp_mat_clean_rv.elf` and C++
  `smp_mat_cpp_arm.elf` / `smp_mat_cpp_rv.elf` (N=1000, B=40 two-thread
  parallel block solvers; 8 KB stack + 8 KB worker stack);
- 2 `shm_cpp` apps: `shm_cpp_prod-arm.elf` / `shm_cpp_cons-riscv.elf`;
- 16 shared-library test apps: `sa`, `sb`, `sh-cppsh`, `cb`, `shx`,
  `myl-fmif-myl1-myl2`, `pc-prov-cons`, `alt` for both ISAs;
- 26 `.lib` fixtures: `shp`, `shq`, `shc`, `cppsh`, `cbk`, `fmif`, `myl1`,
  `myl2`, `prov`, `cons`, `m`, `alt1`, `alt2` for both ISAs.
Use `--apps` to seed a smaller set, or `--app FILE` to add your own app or
library (`tests/rp2350-unix-mixt/`, `docs/new_app.md`).
Every test suite and test app, what it does and how to run it (native, guest,
host): `docs/test_apps.md`.

**Tested on the board:** all four images (`pico2` ARM/RISC-V and
`weact-rp2350` ARM/RISC-V) build, flash and boot on a WeAct RP2350B
(16 MB flash); `mux.py --test` passes 19/19 and `test-shell.py` 48/48 for
every profile/root (before the code-in-flash change). With code only in
flash, a standard 4 MB Pico 2 runs the boot self-test with `--all` and the
test apps (`brd.sh pico2`, 28 December 2026): ARM root 219 / 0, RISC-V root 219 / 0, `bigcpp` included
(`docs/big_code_and_data.md`). The RISC-V no-PSRAM
`.data.amo` AMO copy fix is included. The Linux host gate is 43/43.

The four steps, each described below:

```
 1. xpm install            compilers + OpenOCD      -> xpacks/.bin/
 2. scripts/clone-deps.sh  µOS++ IIIe SMP (git)     -> build/xpacks/@micro-os-plus/
    (+ changes)            cpu_online(), wake placement, PSRAM fixes: on the branches (patches/ = history)
 3. cmake --preset <root>  configure + build        -> build/<root>/*.elf
 4. ./shell.sh --root <root> [--mux]   build, flash with OpenOCD, open the terminal
```

`./shell.sh` does steps 1 to 3 by itself when something is missing. Nothing
in the project depends on a path of one machine: everything is relative to
this folder.

# 2. What you need on the PC

| Tool | Used for |
|---|---|
| `xpm` (Node.js package manager for xPacks), 0.23.2 or newer | installing the compilers and OpenOCD (Section 3) |
| `git` | cloning µOS++ (Section 4) |
| `cmake` ≥ 3.25, `ninja` | building (Section 6) |
| `python3` | `cmake/seed-apps.py`, and the host tools `mux.py`, `xfer.py`, `term.py` |
| the Raspberry Pi Debug Probe (CMSIS-DAP, `2e8a:000c`: `shell.sh` uses only that one) on the board's SWD and UART0 | flashing, and the serial terminal |

The compilers and OpenOCD are **not** taken from the system: xpm installs
them (Section 3).

**The SD card** needs two partitions: partition 1 FAT32 (the files and the
apps), partition 2 raw swap (1 GB). Prepare a blank card once, on Linux or
macOS, with the card in a USB reader:

```sh
lsblk                                        # find the card, e.g. /dev/sdX
sudo scripts/format-sdcard.sh /dev/sdX 1024  # ALL DATA ON IT IS ERASED
# macOS: diskutil list external, then the whole disk:
#   sudo scripts/format-sdcard.sh /dev/diskN 1024
```

The script refuses a device that is not removable or has a partition
mounted, and asks you to type `YES`. Then it writes the MBR (4 MiB
aligned), formats partition 1 as FAT32 (label `RP2350DATA`, 32 KB
clusters), and makes partition 2 the swap area (1024 MiB by default; 16 to
1024). Partition 2 is optional on this port: without it the OS boots with
no swap and is limited to the arena's resident SRAM frames. The swap allocator reserves
the last 256 KB of the partition, so a 1,024 MiB partition gives 262,080
slots (the `free` total shows 1023 MiB). The board finds both
partitions from the MBR at boot. It needs `wipefs`, `sfdisk`, `mkfs.vfat`
and `partprobe`.

# 3. The tools, with xpm

## 3.1 What xpm does here

xPacks are binary tool packages: GCC, OpenOCD, QEMU, CMake and others. `xpm`
installs them by version, the way `npm` installs JavaScript packages:
- **`package.json`** lists the versions a project needs;
- **`xpm install`** makes them available inside the project.

`package.json` pins the three tools both roots need:

```json
"xpack": {
  "minimumXpmRequired": "0.23.2",
  "devDependencies": {
    "@xpack-dev-tools/arm-none-eabi-gcc": "15.2.1-1.1.1",
    "@xpack-dev-tools/riscv-none-elf-gcc": "15.2.0-1.1",
    "@xpack-dev-tools/openocd": "0.12.0-7.1",
    "@xpack-dev-tools/cmake": "3.31.9-1.1",
    "@xpack-dev-tools/ninja-build": "1.13.1-1.1"
  }
}
```

| Tool | Why |
|---|---|
| Arm GCC `15.2.1-1.1.1` | the ARM root, and the Arm apps and `arm_sup` of the RISC-V root |
| RISC-V GCC `15.2.0-1.1` | the RISC-V root, and the RISC-V apps and `rv_sup` of the ARM root |
| OpenOCD `0.12.0-7.1` | flashing; it has the RP2350 target (`target/rp2350.cfg`) |
| CMake `3.31.9`, Ninja `1.13.1` | configure and build, the same on every host (macOS has neither) |

Each root needs **both** compilers: it also builds the apps of the other ISA.

## 3.2 Installing

```sh
cd /home/dan/Downloads/PICO2/mmu-pico2
xpm install
```

`xpm install` works in two places:
1. **The global store `~/.local/xPacks/`.** It downloads each tool version
   that is not there yet. A version already there, for example installed for
   another project, is reused and not downloaded again.
2. **The project.** It links each tool into `xpacks/@xpack-dev-tools/<tool>`,
   and every executable into **`xpacks/.bin/`**:

```
xpacks/.bin/arm-none-eabi-gcc   -> ../@xpack-dev-tools/arm-none-eabi-gcc/.content/bin/arm-none-eabi-gcc
xpacks/.bin/riscv-none-elf-gcc  -> ../@xpack-dev-tools/riscv-none-elf-gcc/.content/bin/riscv-none-elf-gcc
xpacks/.bin/openocd             -> ../@xpack-dev-tools/openocd/.content/bin/openocd
xpacks/.bin/cmake               -> ../@xpack-dev-tools/cmake/.content/bin/cmake
xpacks/.bin/ninja               -> ../@xpack-dev-tools/ninja-build/.content/bin/ninja
```

`xpacks/` is in `.gitignore`: each machine creates it with `xpm install`.

## 3.3 Who uses `xpacks/.bin`

- **`CMakePresets.json`** puts `${sourceDir}/xpacks/.bin` first in `PATH`, so
  the toolchain files find `arm-none-eabi-gcc` / `riscv-none-elf-gcc` there.
  CMake stores the full path of the compiler it found.
- **`CMakeLists.txt`** stops configuring if that compiler is not in
  `xpacks/.bin`, so a system compiler is never used by mistake.
- **`cmake/guest-apps.cmake`** finds the compilers for the apps
  (`ARM_GCC`, `RV_GCC` and the two `objcopy`) only in `xpacks/.bin`.
- **`shell.sh`** puts `xpacks/.bin` first in `PATH`, runs `xpm install` if
  one of the three tools is missing there, and flashes with
  `xpacks/.bin/openocd`. `OPENOCD=<file>` overrides it.

## 3.4 Changing a tool version

1. Edit the version in `package.json`.
2. Run `xpm install` again.
3. Start the builds from scratch, so CMake takes the new compiler:

```sh
cmake --fresh --preset arm
cmake --fresh --preset riscv
```

To rebuild the links from nothing, run `rm -rf xpacks && xpm install`. This
deletes only the links; the global store keeps the tools.

# 4. Cloning µOS++ IIIe SMP

## 4.1 The procedure: `scripts/clone-deps.sh`

```sh
scripts/clone-deps.sh            # default folder: build
```

It clones **only the packages the two roots use**, from
`https://github.com/dan-maio`. They go into `build/xpacks/@micro-os-plus/`:

| Package (git repository) | Branch, pinned commit | Gives (CMake INTERFACE target) | Used by |
|---|---|---|---|
| `micro-os-plus-iii` | `smp-development-8.1`, `5ff90376` + `patches/micro-os-plus-iii/` (3: 0007–0009) | `micro-os-plus::iii`: the kernel; plus the board files in its `tests/platforms/` | both roots |
| `micro-os-plus-iii-cortexm` | `smp-development-8.1`, `0d0ff0e` + `patches/micro-os-plus-iii-cortexm/` (1: 0001) | `micro-os-plus::cortexm-rp2350`: the Cortex-M33 port, RP2350 variant | ARM root |
| `micro-os-plus-iii-devices-rp2xxx` | `smp`, `45fb301` (it has no 8.1 branch) | `micro-os-plus::soc-rp2350`: the RP2350 CMSIS device headers, `system_rp2350.c` | ARM root |
| `micro-os-plus-iii-riscv` | `smp-development-8.1`, `f8b79200` + `patches/micro-os-plus-iii-riscv/` (2) | `micro-os-plus::riscv`: the RISC-V port | RISC-V root |

History (mmu-pico2, no longer used here): kernel `smp-2026-11-27`
`3824ea3c`, ports `smp` `c515893` / `b524aa7`, the patches upstream.

The `build/xpacks/@micro-os-plus/<package>` folder layout is the one that
`xpm run link-deps` creates in the µOS++ tests. Each package keeps its own
`CMakeLists.txt`, and the project uses it as it is (Section 6.2).

## 4.2 Details

- **Real clones:** these are full git clones of their branches, so
  `git log`, `git diff` and `git pull` work in them.
- **Re-running:** running the script again is safe. A package already cloned
  is left alone, and only the patches not yet on the local branch
  `tlb-smmu-local` are applied (Section 5). The CMake configure runs it, and
  a patch added to `patches/` makes the next build configure again: the
  patches are applied at each build. A patch changed in place (same
  subject) is not applied again: delete `build/xpacks`.
The commits are pinned in `clone-deps.sh` (the commits dan-maio's
`micro-os-plus-iii-suite`, branch `smp-development-8.1`, pins), so a fresh
clone builds what was tested;
`patches.md` says how to move to newer ones, and where the SMP µOS++
comes from (dan-maio's fork; upstream µOS++ is single-core).

- **Other branches or a mirror:** set them from the environment:

```sh
UOS_GIT_BASE=https://github.com/dan-maio \
UOS_KERNEL_BRANCH=smp-development-8.1 UOS_CORTEXM_BRANCH=smp-development-8.1 \
UOS_RISCV_BRANCH=smp-development-8.1 UOS_RP2XXX_BRANCH=smp  scripts/clone-deps.sh
```

- **Starting over:** `rm -rf build/xpacks`, then run the script again. The
  build folders `build/arm` and `build/riscv` can stay.

# 5. Patching the kernel

> **In this tree (µOS++ 8.1):** applied at each build, on the
> `smp-development-8.1` branches: kernel 0007–0009, RISC-V port 0001–0002,
> Cortex-M port 0001. Kernel 0001–0006 and Cortex-M port 0002 are in these
> branches since 31 December 2026: their files are in the `merged/` folders,
> as history (`patches.md`, first section). The steps of Section 5.2 are
> those used.
>
> **History (mmu-pico2, no longer used here).** The patches below
> were applied by `clone-deps.sh` until 30 December 2026. Since then they
> are commits on the dan-maio `smp` branches
> (kernel `caa3e55e`…`3824ea3c`, RISC-V port `049c902`, `b524aa7`, Cortex-M
> port `c515893`, SCL `ff09f50`…`4605693`, common-elf-reader `6dce250`):
> `clone-deps.sh` pins those commits and applies nothing. `patches/` stays
> as history (`patches.md`, Section 0).

## 5.1 The patches

`main.cpp` needs two kernel changes that are not on the dan-maio branch, and
the platforms' PSRAM and Core 1 launch code get four fixes, a mutex built
before the scheduler starts takes no kernel lock, and hooks at a context
switch let the OS end a faulty app. They are kept as `git format-patch` files
in `patches/micro-os-plus-iii/` (8 patches) and, for the RISC-V port,
`patches/micro-os-plus-iii-riscv/` (2 patches):

| Patch | Files | What it does |
|---|---|---|
| `0001-rtos-SMP-CPU-hot-plug-scheduler-cpu_online.patch` | `include/cmsis-plus/rtos/os-sched.h`, `src/rtos/os-core.cpp`, `src/rtos/os-thread.cpp` | `scheduler::cpu_online (cpu, false/true)` takes a CPU out of thread scheduling and brings it back, without touching any thread's affinity. An offline CPU runs only its idle thread. `cpu_online (cpu)` reads the state. |
| `0002-rtos-SMP-wake-placement-a-woken-thread-goes-to-an-id.patch` | `src/rtos/os-thread.cpp` | In `thread::resume()`, a woken thread is offered first to another online CPU that is idle (an IPI to it). Without this, every woken thread lands on the CPU that runs the clock. |
| `0003-pico2-psram-no-on-a-volatile-loop-counter-C-20-Wvola.patch` | `tests/platforms/cortexm-pico2/glue/psram.cpp`, `tests/platforms/riscv-pico2/src/psram.cpp` | The PSRAM reset delays no longer use `++` on a volatile counter (deprecated in C++20, `-Wvolatile`); the delays are the same. |
| `0004-cortexm-pico2-psram-really-drain-the-direct-mode-RX-.patch` | `tests/platforms/cortexm-pico2/glue/psram.cpp` | ARM root: `(void) reg (QMI_DIRECT_RX)` did not read the register in C++, so the RX FIFO was never drained (after the reset commands and the ID read's header). A `drain_rx ()` helper reads it, as the RISC-V platform does. |
| `0005-cortexm-pico2-multicore-no-on-a-volatile-guard-count.patch` | `tests/platforms/cortexm-pico2/glue/multicore.cpp` | ARM root: the Core 1 launch's guard counter no longer uses `++` on a volatile (`-Wvolatile`); the same wait. |
| `0006-rtos-mutex-no-kernel-lock-before-the-scheduler.patch` | `src/rtos/os-core.cpp`, `src/rtos/os-mutex.cpp` | A mutex constructed before the scheduler runs (a static one, before `main`) no longer calls `resume_all ()`: its list is empty, and taking the SMP kernel lock there can deadlock on the RP2350's hardware spinlock while the other core is still in its boot ROM. |
| `0007-rtos-hooks-at-a-context-switch-to-end-a-faulty-threa.patch` | `include/cmsis-plus/rtos/os-thread.h`, `src/rtos/os-core.cpp` | Two weak hooks at a context switch, and `thread::acquired_mutexes ()`: an app whose stack is damaged, or that must end, is sent to a clean end by editing its saved context, instead of stopping the system. |
| `0008-riscv-pico2-core-1-starts-with-mscratch-0.patch` | the RISC-V platform for the RP2350 | Core 1 starts with `mscratch` = 0: the trap entry reads there whether the core was in U-mode. |
| `micro-os-plus-iii-riscv/0001-port-apps-in-U-mode-...patch` | the RISC-V port's trap entry and switch | With `RISCV_USER_MODE`: a trap from U-mode puts its frame on the thread's OS stack, `sp` is saved in the frame, and a hook runs at each switch. For `exec -u` (`docs/TLB-SMMU-MIXT.md`, 6.4). |
| `micro-os-plus-iii-riscv/0002-port-frames-kept-off-an-M-mode-...patch` | the RISC-V port's trap return and switch | The switch-in hook may move a thread's frame; a frame not just below the thread's `sp` keeps its traps off its stack (`mscratch`). For the stack guard of apps in M-mode. |

`main.cpp` calls `cpu_online (1, false)` before Core 1 switches ISA to run a
guest app, and `cpu_online (1, true)` when Core 1 comes back. Meanwhile
Core 0 runs every thread.

## 5.2 How they are applied (in this tree, at each build; in mmu-pico2 until 30 December 2026)

After cloning, `clone-deps.sh` does this in the kernel clone:

```sh
git switch -c tlb-smmu-local               # a local branch on the pinned commit 5ceef2e8
git am patches/micro-os-plus-iii/*.patch   # one commit each, author and message kept
```

The clone of `micro-os-plus-iii-riscv` gets its patch the same way.

- **If a patch does not apply:** the script undoes the `git am`, deletes the
  branch and stops with an error.
- **Already patched:** if the branch `tlb-smmu-local` exists, only the
  patches whose subject is not on it yet are applied (so a new patch reaches
  an existing clone at the next run); with none missing, nothing is done.
- **To see them:**

```sh
git -C build/xpacks/@micro-os-plus/micro-os-plus-iii log --oneline -5
```

## 5.3 Where the patches came from

Patches 1 and 2 are the commits `94f3ae66` (`cpu_online()`) and `aa8d0247`
(wake placement) of the local µOS++ work tree, rebased onto
`smp-2026-11-27`; patches 3–6 were made in the clone's
`tlb-smmu-local` branch.
- **Patch 1** applied as it was.
- **Patch 2** had one moved context line. The code change is the same.

To refresh them after changing the kernel branch:
1. Apply them there, fixing any conflict by hand.
2. Run `git format-patch <branch>..tlb-smmu-local` again into
   `patches/micro-os-plus-iii/`.

# 6. Building with CMake

> For a detailed walkthrough of the source layout, CMake configure pipeline,
> generated files, app/supervisor build rules and profile JSON validation,
> see [`docs/code_organization_and_build.md`](docs/code_organization_and_build.md).

## 6.1 The commands

```sh
# Pico 2 profile (default: os_config.json, 4 MB flash, UART0 GPIO0/1)
cmake --preset arm   && cmake --build --preset arm     # -> build/arm/rp2350-unix-lite.elf
cmake --preset riscv && cmake --build --preset riscv   # -> build/riscv/rp2350-unix-mixt-rv.elf

# WeAct RP2350B profile (os_config-weact-rp2350.json, 16 MB flash, UART0 GPIO0/1)
cmake --preset weact-arm   && cmake --build --preset weact-arm     # -> build/weact-arm/rp2350-unix-lite.elf
cmake --preset weact-riscv && cmake --build --preset weact-riscv   # -> build/weact-riscv/rp2350-unix-mixt-rv.elf
```

`CMakePresets.json` defines, for each root and profile:
- the generator, Ninja;
- the build folder: `build/arm` / `build/riscv` for `pico2` and
  `build/weact-arm` / `build/weact-riscv` for `weact-rp2350`;
- the toolchain file: `cmake/toolchains/arm-none-eabi-gcc.cmake` or
  `riscv-none-elf-gcc.cmake`, copied from the µOS++ tests;
- `PATH`, with `xpacks/.bin` first;
- `INTERACTIVE_SHELL=ON`, and `BOARD_PROFILE=pico2` or `weact-rp2350`.

For a custom build folder, pass `-DBOARD_PROFILE=pico2` or
`-DBOARD_PROFILE=weact-rp2350` at configure time. The ISA of a build is the
toolchain's: `CMAKE_SYSTEM_PROCESSOR` is `arm` or `riscv`.

### Host-Linux portability gate

Every C/C++ app and library source must also build and run on hosted Linux.
The host build uses `tests/rp2350-unix-mixt/host/unix_host.h` (shimming
libunix with POSIX/threads/SHM) and builds all apps, library fixtures and
library test apps as Linux binaries/shared objects:

```sh
make -C tests/rp2350-unix-mixt/host test
```

See `tests/rp2350-unix-mixt/host/README.md` and `docs/new_app.md` §2.1.

## 6.2 What the configure step does (`CMakeLists.txt`)

1. **Checks** that the compiler is the xPack in `xpacks/.bin` (Section 3.3).
2. **Reads the options** (Section 6.5).
3. **Adds the µOS++ clones** with `add_subdirectory()`. The ARM root adds
   `micro-os-plus-iii`, `-cortexm` and `-devices-rp2xxx`; the RISC-V root
   adds `micro-os-plus-iii` and `-riscv`. If one is missing, configuring
   stops: "run scripts/clone-deps.sh first".
4. **Defines the board** `micro-os-plus::board` with
   `cmake/board-rp2350-arm.cmake` or `cmake/board-rp2350-riscv.cmake`;
   the selected profile JSON selects the UART pins (GPIO0/1 on both `pico2`
   and `weact-rp2350`) and LED (GPIO25).
5. **Adds the MMU library** `tlb-smmu::tlb-smmu` (`tlb_smmu/CMakeLists.txt`).
6. **Reads the selected profile JSON** (`os_config.json` for `pico2`,
   `os_config-weact-rp2350.json` for `weact-rp2350`) and writes
   `gen/os_config.h` (`cmake/os-config.cmake`, Section 6.6).
7. **Adds the apps** and the seed header (`cmake/guest-apps.cmake`).
8. **Defines the OS image** (`add_executable`): `main.cpp` and `fat32.cpp`,
   linked with `tlb-smmu::tlb-smmu`, `micro-os-plus::board` and `-lm`.

## 6.3 The libraries: µOS++-style INTERFACE targets

Everything is an **INTERFACE library**, as in µOS++. A target only lists its
sources, include folders, definitions and flags. Its sources are compiled
into the image that links it, with the image's flags (`-O2 -g3`, `gnu11` /
`gnu++20`, `-ffunction-sections`, ...), so there is no static library.

| Target | Defined in | Contents |
|---|---|---|
| `micro-os-plus::iii` | the kernel clone | the µOS++ IIIe SMP kernel, with the patches |
| `micro-os-plus::cortexm-rp2350` | `micro-os-plus-iii-cortexm` | Cortex-M33 port (`os-core-rp2350.cpp`, `semihosting-exit.cpp`) |
| `micro-os-plus::soc-rp2350` | `micro-os-plus-iii-devices-rp2xxx` | RP2350 device headers, `system_rp2350.c` |
| `micro-os-plus::riscv` | `micro-os-plus-iii-riscv` | RISC-V port (startup, trap, CLINT, ...) |
| `micro-os-plus::board` (ARM) | `cmake/board-rp2350-arm.cmake` | the kernel's `tests/platforms/cortexm-pico2` files (multicore, PSRAM, UART, clocks, LED, `boot.S`, vectors), the pins, the clock (`PICO2_SYS_CLK_KHZ`), `-mcpu=cortex-m33 -mfloat-abi=hard` |
| `micro-os-plus::board` (RISC-V) | `cmake/board-rp2350-riscv.cmake` | the kernel's `tests/platforms/riscv-pico2` files, `tests/rp2350-unix-mixt/root-rv/include` (`os-app-config.h`), the pins, the clock, `-march=rv32ima_..._zcmp` |
| `tlb-smmu::tlb-smmu` | `tlb_smmu/CMakeLists.txt` | `libtlb_smmu`: the core, the VMA and SHM code, plus `tlb_mpu.c` / `tlb_fault_m33.S` (Arm) or `tlb_pmp_rv.c` (RISC-V), the tiered swap, and the SD backend chosen by `SD_PIO_SDIO` |

**SRAM placement.** The linker scripts keep the MMU code in SRAM:
- `tests/rp2350-unix-lite/unix.ld` for the ARM root;
- `tests/rp2350-unix-mixt/root-rv/unix_rv.ld` for the RISC-V root.

They select its objects by path, `*/tlb_smmu/src/*`, in place of the old
archive name `libtlb_smmu.a`.

## 6.4 The apps and the seed header (`cmake/guest-apps.cmake`)

The apps are freestanding: no kernel, no libc. Every one is an `.ELF`,
a relocatable object with `main (argc, argv)` and libunix. On this no-PSRAM
port, `exec` streams the file from the SD card and links the app and its
needed libraries into a flash extent of the app store (code runs XIP); its
globals go to the 24 KB SRAM cache region and its heap and main stack to
the SRAM pool (`pico2` 160 KB on ARM / 128 KB on RISC-V; `weact-rp2350`
the same). The build refuses a seeded app file bigger than the app
store (`app_store_mb`) and a seeded library bigger than 1 MB. Half of them are for the other ISA, so they are built
with custom commands that call both compilers from `xpacks/.bin`:
`app_elf()` builds libunix for both ISAs, links each app with it (`gcc -r`,
`apps/app_elf.ld`) and strips it; `app_lib()` builds the `.lib` fixtures.
`sup_bin()` builds the guest supervisor, the one raw binary left (not an
app, not a file on the card):

| Built | From | Flags |
|---|---|---|
| 7 Arm apps + `mat_arm` | `tests/rp2350-unix-lite/apps/*.c`, `tests/rp2350-unix-mixt/solver/mat_arm.c` | Cortex-M33, hard float, `-Os -fno-pic -mlong-calls`, `-r`, `apps/app_elf.ld` |
| 7 RISC-V apps + `mat_rv` | `tests/rp2350-unix-lite/apps_rv/*.c`, `tests/rp2350-unix-mixt/solver/mat_rv.c` (+ `-lgcc`, soft float) | `rv32imc_zicsr_zifencei_zba_zbb_zbs`, `-Os -mcmodel=medany -mno-relax`, `-r`, `apps/app_elf.ld` |
| Library test apps and `.lib` fixtures | `tests/rp2350-unix-mixt/libs/` (both ISAs: `sa`, `sb`, `sh-cppsh`, `cb`, `myl-fmif-myl1-myl2`, `pc-prov-cons` and `shp`, `shq`, `shc`, `cppsh`, `cbk`, `fmif`, `myl1`, `myl2`, `prov`, `cons`, `m`, `alt1`, `alt2`) | same flags; C++ with `-std=gnu++20 -fno-exceptions -fno-rtti -fno-threadsafe-statics -fno-use-cxa-atexit`; libunix/libgcc symbols localized |
| `rv_sup` (ARM root only; with the C/C++ runtime of RISC-V guests) | `tests/rp2350-unix-lite/rv_sup/` | `rv_sup.ld`: 8 KB at `0x2007C000` (SRAM), its C++ runtime (libsupc++, the DWARF unwinder) at `0x102F0000` (flash, in the ARM root's image) |
| `arm_sup` (RISC-V root only; with the C++ runtime of ARM guests) | `tests/rp2350-unix-mixt/arm_sup/` | `arm_sup.ld`, at `0x2007A000` (20 KB) |

Only the apps chosen with `APPS` (default `all`) are built. The prebuilt
files of `EXTRA_APPS` are added to them (Section 7.7). `cmake/seed-apps.py`
then packs them into `build/arm/gen/seed_apps.h`
(`build/riscv/gen/seed_apps_rv.h` for the RISC-V root): one array per app,
plus a table `g_seed_apps[]` of names, data and sizes (`SEED_NAPPS` rows).
The guest supervisor gets its own array (`g_seed_rv_sup_bin[]` /
`g_seed_arm_sup_bin[]`; `rv_sup`'s flash part, `g_seed_rv_sup_xip_bin[]`,
is placed at `0x102F0000` by `unix.ld`). `main.cpp` includes the header, so the apps are
inside the firmware. At every boot, `main.cpp` writes every app in the table
to the FAT32 partition of the SD card.

### 6.4.1 Build categories and host apps

The project builds three different kinds of binaries, plus two kinds of
tests. They must not be confused: only the **built-in** apps are compiled by
CMake into the firmware, while the **standalone** apps and libraries are built
by their own Makefiles and are only added to the image/card by `shell.sh`
options. The **host** build is a separate Linux portability test, not an
RP2350 executable.

| Category | Source | Built by | Output location | Use |
|---|---|---|---|---|
| **Built-in apps** | `tests/rp2350-unix-lite/apps/`, `apps_rv/`, `tests/rp2350-unix-mixt/solver/`, `tests/rp2350-unix-mixt/shm_cpp/` | CMake `cmake/guest-apps.cmake` (`BUILTIN_APPS`) | `build/<root>/apps/<name>.ELF` (and `.elf.full` intermediate) | Embedded in the firmware image; selected by `APPS` / `--apps` / `--all` and seeded to FAT32 at every boot |
| **Standalone examples** | `calc/`, `oper/`, `tpc/`, `tpc-split/`, `cppdemo/`, `cppeh/`, `uosapi/`, `fmap/`, `big/`, `bigcpp/`, `huge/` | Their local `Makefile` | Inside each source folder (`*.elf`, `*.lib`) | Added with `--app` (`EXTRA_APPS`) or copied once with `--push`; `shell.sh --all` builds and adds only `bigcpp/` |
| **Library test fixtures/apps** | `tests/rp2350-unix-mixt/libs/` | CMake `cmake/guest-apps.cmake` (`LIB_TEST_APPS`, `app_lib()`) for the image; `libs/Makefile` for standalone copies | `build/<root>/apps/*.ELF`, `*.LIB` (Makefile: inside `libs/`) | Shared-library tests (`sa`, `sb`, `sh`, `cb`, `shx`, `myl`, `pc`, `alt`); seeded by default (`APPS`), or copied with `--push` |
| **Host apps & libraries** | Same C/C++ app/library sources, plus `tests/rp2350-unix-mixt/host/` | `make -C tests/rp2350-unix-mixt/host` (host `gcc`/`g++`) | `build/host/bin/`, `build/host/lib/` | Linux portability gate only; never embedded in the firmware or put on the SD card |
| **Board tests** | `mux.py --test`, `test-shell.py` | Python scripts on the PC | Host side; talk to the board over UART0 | `shell.sh --root <root> --flash --test` |
| **Host tests** | `tests/rp2350-unix-mixt/host/run_host_tests.py` + host shim `unix_host.h` | `make -C tests/rp2350-unix-mixt/host test` | `build/host/run/` | Run the app/library logic on Linux without a board |

**Built-in apps** (`hello`, `vmem`, `smp`, `prod`, `cons`, `quiet`, `case`,
`mat_arm`, `mat_rv`, `smp_mat_clean_arm`, `smp_mat_clean_rv`, `smp_mat_cpp_arm`, `smp_mat_cpp_rv`, `shm_cpp_prod-arm`,
`shm_cpp_cons-riscv`) are compiled by
CMake into `build/<root>/apps/`, packed into `gen/seed_apps*.h`, and copied
onto the SD card at boot only when selected. They are part of the firmware
image.

**Standalone apps** are normal Makefile programs: they keep their output in
their source folders and reach the image only through `--app`
(`EXTRA_APPS`); `shell.sh --all` builds just `bigcpp/` with `make` and
passes its files as `EXTRA_APPS`. The library fixtures and their test apps
in the image are built by CMake (`LIB_TEST_APPS`, `app_lib()`), not by
`libs/Makefile`. `--push` copies a single file to
the card without reflashing.

**Host apps** are the same sources compiled as ordinary Linux executables
and shared libraries with `tests/rp2350-unix-mixt/host/unix_host.h` under
`#ifdef __linux__` instead of libunix. The shim maps the small libunix
surface onto POSIX (pthreads, `mmap`/`malloc`, POSIX shared memory, flat
files, `SIGINT`/`SIGTERM` stop requests, atomic adds) and `sys_getasid()`
returns 1; host `mmap` treats `MAP_FIXED` as a hint. The host build is a
**portability and logic gate**, not an RP2350 emulator: it does not emulate
the MMU/SD swap, guest supervisors, hardware registers, or flash app store.
Target `.ELF` files cannot be executed directly on Linux; the host gate
rebuilds the sources with the host compilers and runs them under
`build/host/bin/`. The target-only newlib shim (`libs/libc/sys.c`) is empty
on Linux, and host builds use the system libc.

## 6.5 Options

Give them with `-D` when configuring. `shell.sh` passes its own options this
way. Changing one reconfigures the same build folder, and Ninja recompiles
only what changed.

| Option | Default | Meaning |
|---|---|---|
| `BOARD_PROFILE` | `pico2` | board/resource profile and JSON file: `pico2` (`os_config.json`, 4 MB Flash, UART0 GPIO0/1) or `weact-rp2350` (`os_config-weact-rp2350.json`, 16 MB Flash, UART0 GPIO0/1) |
| `PICO2_NO_PSRAM` | `ON` | no PSRAM on both profiles: SRAM L2 table pool, lean boot, streamed flash app cache with SRAM cache globals (data files off on pico2) |
| `SYS_KHZ` | `250000` | system clock, kHz |
| `SD_SPI_MHZ` | `12` | SD clock, MHz (`shell.sh --sd-mhz`; 12 MHz validated on Pico 2) |
| `SD_PIO_SDIO` | `OFF` | Rejected when `ON`: external microSD is SPI0 GPIO16-19 only on both boards |
| `INTERACTIVE_SHELL` | `ON` in the presets | `OFF` = non-interactive; on no-PSRAM builds it runs the short boot self-test (`bigcpp`, `exec -l`) and exits (upstream PSRAM build runs the full self-test) |
| `EXTRA_DEFS` | empty | extra definitions, a `;` list, e.g. `UNIX_SWAP_KIND=TLB_SWAP_SDCARD` |
| `APPS` | `all` | built-in apps, mat solvers and shared-library tests/libs in the image and on the card: `all`, `none`, or names (`--all`, `--apps`, Section 7.7) |
| `EXTRA_APPS` | empty | your own prebuilt apps, absolute paths, a `;` list (`--app`, Section 7.7) |
| `UOS_XPACKS_DIR` | `build/xpacks` | where `@micro-os-plus/` is |

The OS's sizes are not `-D` options: they are in the selected JSON
(`os_config.json` for `pico2`, `os_config-weact-rp2350.json` for
`weact-rp2350`; Section 6.6).

Example, build with only the hello and mat apps:

```sh
cmake --preset arm -DAPPS="hello-arm hello-riscv mat-arm mat-riscv" && cmake --build --preset arm
```

`-DSD_PIO_SDIO=ON` is refused for the standard Pico 2 (SPI0 GPIO16-19 only).


## 6.6 The OS constants (`os_config*.json`, `BOARD_PROFILE`)

The sizes the OS is built with are in the selected JSON file at the top of
the folder: **`os_config.json`** for `BOARD_PROFILE=pico2` (default) and
**`os_config-weact-rp2350.json`** for `BOARD_PROFILE=weact-rp2350`. The two
files have the same schema and the same source code; only their parameters
and the profile's board pins differ. At configure time `cmake/os-config.cmake`
reads the selected file, checks it, and writes `build/<preset>/gen/os_config.h`:
one `#define` per key, the key in upper case (`max_procs` → `MAX_PROCS`).
`main.cpp`, `rv_sup` and `arm_sup` include that header; `xfer.py` reads the
selected file for its size limit. Editing a file re-runs the configure step
at the next build; a value the code cannot take (an app area outside
PSRAM's free gap, a frame count that is not a multiple of 4 KB, too many
guest tasks for the mailbox, ...) stops the configure step with a message.
A value is a number, or a `"0x..."` string; each key has a `doc` line.

The table gives the `pico2` value with the `weact-rp2350` value in brackets
where different:

| Key | `pico2` [`weact-rp2350`] | Meaning |
|---|---|---|
| `uart_tx_pin`, `uart_rx_pin`, `led_pin` | `0`, `1`, `25` [same] | Board pins: UART0 console TX/RX and onboard LED GPIO (0–47) |
| `frames_kb` | `64` [`64`] | nominal 4 KB frames in the shared SRAM arena (multiple of 4) |
| `frames_min_kb` | `64` [`64`] | TLB floor kept in the shared arena (16 × 4 KB) |

| `max_procs` | `3` [`5`] | cap on apps running at once (0 = the OS decides, up to `MAX_PROC_SLOTS = 16`); a descriptor (about 0.9 KB) comes from the SRAM pool on admission and is freed on reap |
| `default_stack_kb` | `8` [`12`] | main-thread stack of an app that declares none (`UNIX_APP_NEEDS`, `docs/new_app.md` §13.1) |
| `thread_stack_kb` | `2` [`3`] | second-thread stack of an app that declares none; taken from the pool at `thread_create` |
| `default_heap_kb` | `4` [`6`] | heap of an app that declares none (both ISAs) |
| `uos_threads_per_proc` | `1` [`2`] | threads an app may create through the µOS++ API (ARM root), besides its main and second threads; libtlb_smmu gets `MAX_PROC_SLOTS × (2 + this)` = 48 [`64`] thread binds |
| `sram_pool_kb_arm`, `sram_pool_kb_riscv` | `160`, `128` [`160`, `120`] | configured SRAM pool budget of each root: every app's heap and main stack, process descriptors, second-thread
stacks, and `rx` / `tx`. Smaller on RISC-V so its µOS++ heap stays usable |
| `guest_max_tasks` | `3` [`5`] | mailbox task slots for guests on Core 1, allocated per guest process; 1 to 8 (the 1 KB mailbox) |
| `l2_tables`, `vram_window_mb` | `48`, `32` [same] | SRAM 2 KB page-table pool (48 × 2 KB = 96 KB: 32 for the 32 MB window plus per-space L1/VMA tables; SHM at `0x61F00000`, fixed shared-library window 4 MB at `0x61B00000`–`0x61EFFFFF`) |
| `app_area_base`, `app_area_kb`, `app_area_align`, `app_area_blocks` | `"0x11080000"`, `512`, `32`, `96` [same] | PSRAM app-area keys retained for validation; **unused on both profiles** (`PICO2_NO_PSRAM=1`) |
| `lib_window_base`, `lib_window_kb`, `lib_area_kb`, `psram_heap_kb` | `"0x11100000"`, `64`, `512`, `1024` [same] | PSRAM library-window/heap keys retained for validation; **unused on both profiles** (non-share libraries link with the app in flash extents; `.unix_share` units use the fixed-VA window) |
| `flash_base`, `flash_mb` | `"0x10000000"`, `4` [`16`] | Pico 2 4 MB [`WeAct RP2350B 16 MB`] QSPI Flash |
| `app_store_base`, `app_store_mb` | with care | must stay above the kernel image (the link checks it): with the default 64-file seed set `pico2` ends at `0x100fd9d0` (ARM) / `0x101106b8` (RISC-V), and on the ARM root `rv_sup` occupies the 64 KB slot at `0x102F0000`; its app store is 1 MB at `0x10300000`–`0x103FFFFF` (streamed app cache, `.lib` cache, shared units; data files disabled). `weact-rp2350` uses 12 MB at `0x10400000`–`0x10FFFFFF` (ends `0x100fe4d0` / `0x10111228`) with app cache, data files and `.lib` cache enabled |
| `flash_data_files` | `0` [`1`] | `1` enables `flash put` / data files in the app store and `sys_flash_map` / `sys_flash_mmap` / `sys_flash_mmap_rw`; `0` disables them |
| `flash_cache_globals_kb` | `24` [`24`] | SRAM region for cached apps' globals without PSRAM (must be a multiple of 4 KB) |

The PSRAM keys are kept because the same JSON schema is shared with the
upstream PSRAM build; `PICO2_NO_PSRAM=1` makes them unused. Section 6.6.1
says what each change costs and what checks it.

### 6.6.1 Changing a value: what is safe, what is not

**Who checks what.** Three checks run at build time; nothing checks at
run time that a value suits the apps:

| When | What it refuses |
|---|---|
| configure (`cmake/os-config.cmake`) | a key missing or not a number; `frames_kb` not a multiple of 4 or above 2048 (`TLB_MAX_FRAMES` 512); `max_procs` outside 0–16; `16 × (2 + uos_threads_per_proc)` above 64 (`MAX_PROC_SLOTS`; libtlb_smmu's thread binds); `default_stack_kb` or `thread_stack_kb` 0 or above 64; a pool not a multiple of 4, or smaller than `default_stack_kb + default_heap_kb + thread_stack_kb`; `guest_max_tasks` outside 1–11; `app_area_align` not a power of two, or below 8; `app_area_base` not aligned to it; an app area outside PSRAM's free gap `0x11080000`–`0x110FFFFF`, or under 320 KB (256 KB of it hold the cached apps' globals);  `app_area_blocks` below 2; `lib_window_base` not `0x11100000`; `lib_window_kb` not a multiple of 4; `lib_area_kb` not a multiple of `lib_window_kb`, above 4096 or below one window; `psram_heap_kb` not a multiple of 4, or `lib_area_kb + psram_heap_kb` above 4096; an app store not 4 KB aligned or outside the flash |
| compile | the mailbox above 1 KB; fewer thread binds than threads; an app area under 320 KB |
| link | ARM root: SRAM overflow (`region 'RAM' overflowed`). RISC-V root: less than 48 KB of µOS++ heap left (`unix_rv.ld` assert). Both: the kernel image running into the app store |

**The SRAM budget.** The static costs are the shared SRAM arena
`(frames_kb + sram_pool_kb_root) × 1024` (the TLB keeps at least
`frames_min_kb` = 64 KB and lends the rest to the process pool: 56/48 frames on `pico2`, 56/48 on
WeAct when the pool is empty). Other static
costs are the 48-table SRAM page-table pool (96 KB), the 32 KB swap bitmap,
the 24 KB SRAM cache-globals region, and `max_procs` table entries. The pool
is shared at run time: a cached app's globals live in its reserved
cache-globals block and the pool supplies heap + main stack (and the second-thread stack while that thread exists). The full self-test (not run by the lean boot) spawns concurrent `case`
apps up to `max_procs` (3 on `pico2`, 5 on `weact-rp2350`).
`exec` refuses an app that does not fit, naming what it needs and the
largest free block. What is left with today's values (the `--all` build):

| Root | `pico2` spare SRAM | `weact-rp2350` spare SRAM |
|---|---|---|
| ARM | 16,376 B between the linker stack top (`__StackTop` `0x20078008`) and RAM end `0x2007C000` (µOS++ heap 32 KB, boot stack 8 KB; arena, 48 table slots, swap bitmap and 24 KB cache globals are inside `.bss`, already counted) | 16,216 B (`__StackTop` `0x200780a8`; 224 KB ARM `s_sram` storage (64 KB TLB floor + 160 KB process pool), 48 table slots 96 KB, 24 KB SRAM cache globals in `.bss`) |
| RISC-V | µOS++ heap = **49,584 B (~48 KB)** from `_Heap_Begin` `0x2006de50` to `_Heap_Limit` `0x2007A000` in the current build; link refuses less than 48 KB | µOS++ heap = **49,456 B (~48 KB)** from `_Heap_Begin` `0x2006ded0` to `_Heap_Limit` `0x2007A000`; above the 48 KB link assert |

The RISC-V heap is used at run time (µOS++, `new`). The ARM root runs
with 32 KB (its main/shell thread stack is 16 KB; the RISC-V root's is
8 KB in CMake). Spend that margin with care; the WeAct profile has less
static margin than Pico 2 (especially on ARM), though both build cleanly.

**Key by key:**

| Key | Change freely? | What a change does |
|---|---|---|
| `frames_min_kb` / `sram_pool_kb_*` | yes, within the SRAM budget | `frames_min_kb` is the TLB floor (64 KB / 16 frames); `frames_kb` adds to the shared arena. `test-shell.py` and `mux.py --test` read the board's frame count from `free` and check all frames return free (56 ARM, 48 Pico 2 RV, 46 WeAct RV when the pool is empty) |

| `max_procs` | yes, 0 to 16 | a cap on concurrent processes (0 = the OS decides up to `MAX_PROC_SLOTS = 16`). Each process costs a descriptor from the SRAM pool (about 0.9 KB, freed on reap) and `2 + uos_threads_per_proc` thread binds. More processes do not make the pool bigger: they share it. `pico2` caps at **3**; `weact-rp2350` at **5**; `test-shell.py` and `mux.py --test` spawn 3 apps at once on both. above 8 an app gets no `mux` terminal (8 channels); guests are limited by `guest_max_tasks` separately |
| `default_stack_kb` | with care | the main-thread stack of every app that declares none, native or guest. `pico2` default is 8 KB, `weact-rp2350` is 12 KB; `mat-arm`/`mat-riscv` declare 16 KB; a stack overflow is not caught at build time and can corrupt memory at run time |
| `thread_stack_kb` | with care | the second thread of a native app that declares none; `pico2` default is 2 KB, `weact-rp2350` is 3 KB, same risk |
| `default_heap_kb` | with care | the heap of an app that declares none: `new` / `malloc` fail when it is full. `pico2` default is 4 KB, `weact-rp2350` is 6 KB |
| `uos_threads_per_proc` | yes, within the binds | configure checks `MAX_PROC_SLOTS (16) × (2 + n) ≤ 64`, so `n` is at most 2. Each costs 24 B of SRAM per process and a thread bind; the threads' stacks come from the app's heap, 2 KB default unless the app asks for another size. `pico2` uses 1, `weact-rp2350` uses 2 |
| `sram_pool_kb_arm`, `sram_pool_kb_riscv` | yes, within the SRAM budget | smaller: fewer apps at once; larger: bigger arena, less link/heap headroom. ARM: bigger until the link overflows. RISC-V: every KB comes off the µOS++ heap. `pico2` 160/128 KB, `weact-rp2350` 160/128 KB (cached apps use heap/stack from the pool; globals are in the 24 KB SRAM cache region) |
| `guest_max_tasks` | yes, 1 to 8 | mailbox task slots for guests, allocated per guest process; each costs 116 B of mailbox and a few words in `rv_sup` / `arm_sup` (`pico2` 3, `weact-rp2350` 5) |
| `app_area_base`, `app_area_kb` | PSRAM-only keys | Retained for validation compatibility; no PSRAM app area on either profile (`PICO2_NO_PSRAM=1`). Apps stream to flash extents with globals in the 24 KB SRAM cache region |
| `app_area_align` | PSRAM-only key | `32`; unused without PSRAM (cache-globals blocks use the same alignment) |
| `app_area_blocks` | PSRAM-only key | `96`; unused without PSRAM |
| `lib_window_base` | PSRAM-only key | `0x11100000`; unused without PSRAM (ordinary libraries link with the app; `.unix_share` units use the fixed-VA window) |
| `lib_window_kb` | PSRAM-only key | `64`; unused without PSRAM |
| `lib_area_kb` | PSRAM-only key | `max_procs × lib_window_kb` validation remains; unused without PSRAM |
| `flash_base` | **no** | the hardware's XIP address |
| `flash_mb` | only to match the chip | **4 MB** on the standard Pico 2 (`pico2`), **16 MB** on the WeAct RP2350B (`weact-rp2350`). `free` and the flash writer use it; a value bigger than the chip would write past it. The linker `FLASH` length also follows it (`__os_flash_len`) |
| `app_store_base`, `app_store_mb` | with care | must stay above the kernel image (the link checks it): with the default 64-file seed set the `pico2` image ends at `0x100fd9d0` (ARM, ~0.99 MB) and `0x101106b8` (RISC-V, ~1.06 MB), and on the ARM root `rv_sup`'s flash part takes the 64 KB at `0x102F0000`, so the 1 MB base `0x10300000` leaves room. `weact-rp2350` uses `0x10400000` / 12 MB (images end `0x100fe4d0` / `0x10111228`) for the active flash app cache, `.lib` cache, shared units and data files. `pico2` keeps data files disabled; its 1 MB app store holds the streamed app cache and `FK_LIBFILE` `.lib` copies. |
| `flash_data_files`, `flash_cache_globals_kb` | per profile | `pico2`: `0`, `24` (data files off; the 1 MB app store holds the apps' and libraries' flash copies). `weact-rp2350`: `1`, `24` (data files on, 12 MB app store). `flash_cache_globals_kb` must be a multiple of 4 KB |

**What the file does not set.** These are fixed in the code and the
linker scripts, not in `os_config.json`: the PSRAM map is disabled on Pico 2
(no PSRAM; 48 L2 tables = 96 KB live in SRAM), the SRAM reserved for the
guest supervisors and mailbox (`0x2007A000` / `0x2007C000` up; `rv_sup`'s
flash part at `0x102F0000`), the clock and SD options (`-D`, Section 6.5),
and the app ABI.

**After a change:** build both roots (`cmake --build --preset arm`,
`--preset riscv`), which runs the three checks, then test on the board with
`./shell.sh --root arm --test` or `--root riscv --test` (`mux.py --test`
and `test-shell.py`; add `--mat` to `test-shell.py` for the long solvers).

## 6.7 What a build leaves

| File | What |
|---|---|
| `build/<root>/*.elf` | the image to flash (`rp2350-unix-lite.elf` / `rp2350-unix-mixt-rv.elf`) |
| `build/<root>/*.map` | the linker map |
| `build/<root>/apps/*.ELF`, `*.LIB` | built-in apps, mat solvers, shared-library test apps and `.lib` fixtures |
| `build/<root>/apps/arm_sup.bin` / `rv_sup.bin` | the guest supervisor (a raw binary copied to Core 1's address; not an app) |
| `build/<root>/gen/seed_apps*.h` | the seed header |

`__FILE__` is relative to the project (`-fmacro-prefix-map`), so the flash
image is byte-identical whatever folder the project is in.

# 7. Flashing and running

## 7.1 `shell.sh`

```sh
./shell.sh --root arm --mux        # build + flash the Pico 2 ARM root, then the split-screen terminal
./shell.sh --root riscv --mux      # the same for the RISC-V root
./shell.sh --root arm              # plain terminal (full boot log)
./shell.sh --root riscv --pty      # Linux pseudo-terminals instead of split screen
./shell.sh --root arm --test       # build + flash (or reset), then the two board tests (Section 7.5)
./shell.sh --root arm --spi        # SD over SPI0 (the default)
./shell.sh --root arm --flash      # flash even if the image did not change (else only an SWD reset)
./shell.sh --root arm --sd-mhz 12  # SD clock (12 MHz validated)
./shell.sh --root arm --all        # the default seed set + bigcpp and its libraries (76 files)
./shell.sh --root arm --apps "hello-arm mat-arm" --app myapp-arm.elf   # some apps (Section 7.7)
./shell.sh --mux                   # attach to the running board, no build, no flash
./shell.sh --attach                # plain terminal on the running board
./shell.sh --test                  # the two board tests on the running board
./shell.sh --push FILE.elf         # copy a file to the SD card over UART0
./shell.sh --pull FILE [local]     # copy a file from the SD card to the PC
./shell.sh --cmd "ls"              # run one shell command, print the reply
./shell.sh --dev /dev/ttyACM1 ...  # serial port (default: auto-detect CMSIS-DAP probe)

# WeAct RP2350B profile (16 MB flash, UART0 GPIO0/1, higher SRAM limits)
./shell.sh --board weact-rp2350 --root arm --mux
./shell.sh --board weact-rp2350 --root riscv --test
```

`--board` accepts `pico2` (default) or `weact-rp2350`; it selects the
`arm`/`riscv` or `weact-arm`/`weact-riscv` presets, build folders, JSON
file, board pins, and OpenOCD `FLASHSIZE` (`0x400000` or `0x1000000`).

## 7.2 What `./shell.sh --root <root>` does, in order

1. **Tools.** If `xpacks/.bin` lacks a compiler or OpenOCD, it runs
   `xpm install`. If OpenOCD is still missing, it stops.
2. **µOS++.** If `build/xpacks/@micro-os-plus/micro-os-plus-iii` is missing,
   it runs `scripts/clone-deps.sh` (clone + patches).
3. **Build:**
   `cmake --preset <board-prefix><root> -DBOARD_PROFILE=<board> -DSYS_KHZ=… -DSD_SPI_MHZ=… -DSD_PIO_SDIO=… -DINTERACTIVE_SHELL=ON -DAPPS=… -DEXTRA_APPS=…`,
   then `cmake --build --preset <board-prefix><root>`.
   **If the image is unchanged, the flash is skipped.** `shell.sh`
   keeps the board profile, root and a SHA-256 of the ELF it last flashed in
   `build/.flashed`. When the new build has the same root and the same
   hash, it prints `Image unchanged since the last flash ...: not flashing`,
   resets the board over SWD (the same rescue reset and `reset run`, without
   `program`), so it boots again, and goes on to step 6. `--attach` builds nothing and does not reset: it joins the
   board as it runs. Every change that matters changes the ELF:
   sources, `--sd-mhz`, `--all` / `--apps` / `--app`.
   `--flash` flashes anyway; use it when something else flashed the board
   since (`run.sh`, another tool, another copy of the project), because
   `build/.flashed` cannot know that. The file is written only after a
   verified flash.
4. **Rescue reset** with OpenOCD (`set RESCUE 1`). This brings the chip back
   to its boot ROM, whatever it was running, RISC-V included.
5. **Flash** with `xpacks/.bin/openocd`:
   - halt Core 0;
   - set `ARCHSEL = 0` (both cores Arm), and pulse the Core 1 reset;
   - `reset init`, then `program <ELF> verify`, then `reset run`.

   The boot ROM reads the image's `IMAGE_DEF` and starts it as Arm or as
   RISC-V. The result is judged by the `Verified OK` line, not by OpenOCD's
   exit code: after `reset run`, a RISC-V image takes the Arm debug port
   away, and OpenOCD then exits with 1 although the flash worked.
6. **Terminal.** It opens the serial port with `term.py`, `mux.py` (split
   screen) or `mux.py --pty`. These tools are in `tests/rp2350-unix-mixt/`.
   With `--test`, it runs the two board tests instead (Section 7.5).

## 7.3 After the flash

- **Lean boot (Pico 2 / WeAct, `PICO2_NO_PSRAM=1`):** the full PSRAM/52-app
  self-test is skipped. The boot initializes clocks/UART/LED, Core 1 SMP,
  SD/FAT32, prints `Flash: JEDEC ... 4 MB` (or `16 MB` on WeAct), writes the
  seeded apps/libs (64 files; 72 with `--all`) and README.TXT to FAT32, prints the compact
  status block, runs the short self-test (`bigcpp` when it is on the card,
  `exec -l`; it ends with a `RESULT:` line) and enters the interactive shell (`Interactive shell
  ready on UART0 (115200 8N1). Type 'help'.`). Both profiles report the
  streamed flash store; on `weact-rp2350` the banner says `WeAct RP2350B`,
  `free` shows 56/56 frames (ARM) or 48/48 (RISC-V), 160/128 KB pools and
  24 KB SRAM Cache Data, and the flash store line reports app cache + data
  files on (on `pico2`: 56/56 ARM or 48/48 RV, 160/128 KB pools, data files
  off).
- **Prompt:** with `--mux`, `mux.py` waits for the idle prompt, then switches
  the line to framed mode. The prompt shows the root: `rp2350-arm:/#` or
  `rp2350-riscv:/#`.
- **Running the two solvers together**, each in its own window:

```
rp2350-arm:/# spawn mat-arm.elf mat-riscv.elf
rp2350-arm:/# wait
```

  One solver runs natively. The other runs as a guest on Core 1, which
  switches ISA for it.
- **`wait`** blocks until every running app has finished. It reaps each one
  with a `done [pid=… cpus=… asid=…] NAME (exit 0x…)` line. Ctrl-C asks
  every app to stop: the apps that check `should_stop()` end, and `wait`
  reaps them. Without `wait`, finished apps are reaped later by `ps`,
  `free`, or the next `exec` / `spawn`.
  - **Input is lost meanwhile:** while `wait` runs, it reads the UART
    directly to catch Ctrl-C, so keyboard input to an app window is lost.
- **Close other terminals first:** close any other program that has the
  serial port open before `--mux` or `--pty`. Two readers split the bytes
  between them.

## 7.4 A new app without reflashing

`docs/new_app.md` goes through it step by step: the rules for
apps, building on its own with `make`, checking the binary, the three ways
onto the SD card, and running it. It uses three example apps in
`tests/rp2350-unix-mixt/`: OPER (`oper/`, the smallest, C++), TPC (`tpc/`,
two threads) and TPC-SPLIT (`tpc-split/`, two apps over shared memory).
A fourth one, CALC (`calc/`, ARM only, FPU sum over 8 MB of virtual memory),
has a Makefile of the same kind.
**Apps are `.ELF` files:** a relocatable ELF object (`gcc ... -r`),
loaded by SCL's `scl::reloc` in the OS. A C app is a normal program,
`int main (int argc, char** argv)` with `printf`, `mmap`, `getpid`, ...
from **libunix** (`tests/rp2350-unix-lite/libunix/`, `new_app.md` §4);
`exec myapp-arm.elf a b c` passes the arguments. A C++ app may also use global
objects with constructors and destructors, `new` / `delete`, virtual
functions, exceptions and RTTI: CPPDEMO (`cppdemo/`) and CPPEH (`cppeh/`),
in `new_app.md` §12. They are ARM apps and run on both roots (natively on
the ARM root, as guests on the RISC-V root). The design is in
`docs/cpp_apps_design.md`, the four ARM/RISC-V cases and the limits in
`docs/elf_combinations.md`. On the ARM root a native app may also use
µOS++ itself: threads, mutexes, semaphores, queues, timers, its C API.
UOSAPI (`uosapi/`) is the example; it is built with `ARM_UOS_APP_FLAGS`
from `elf-app.mk`. The threads it creates belong to its process, and
what it leaves is cleaned up when it ends (`docs/psram_flash_apps_design.md`,
"The µOS++ API for apps"). The same C source also builds as a RISC-V
`.ELF` (`oper-riscv.elf`, ...): `tests/rp2350-unix-mixt/elf-app.mk` holds
the flags of both ISAs.
In short:

1. Build the `.ELF` on its own: copy `tests/rp2350-unix-mixt/calc/` (source +
   `Makefile`) and run `make` there.
2. Copy it to the board with `./shell.sh --push myapp-arm.elf` (Section 7.6).
3. Run `exec myapp-arm.elf` (with arguments if you like) or `spawn myapp-arm.elf`
   in the shell.

To put the app into the firmware instead, so it is on the card after every
boot: `./shell.sh --root arm --app myapp-arm.elf` (Section 7.7). To make it a
built-in app compiled from source, add its source to `BUILTIN_APPS` in
`cmake/guest-apps.cmake`. `main.cpp` needs no change.

## 7.5 Board tests: `--test`

```sh
./shell.sh --root arm --test       # build + flash the ARM root, then test it
./shell.sh --root riscv --test     # the same for the RISC-V root
./shell.sh --test                  # test the board that is already running
```

`--test` runs two automated tests over the serial line, one after the other.
The result is printed as `[PASS]` / `[FAIL]` lines per check, then a summary.
`shell.sh` exits with 0 only if both pass.

| Order | Test | What it checks |
|---|---|---|
| 1 | `mux.py --test` | It waits for the idle prompt (after a flash or a reset, the lean boot enters the shell directly), then switches to framed mode (`mux on`). It checks that `exec` of the two-thread app returns at once, that `ps` and `kill` work (`cpus=0+1`), and that three apps at once (`spawn hello-arm.elf vmem-arm.elf <smp>`) each open and close a window. It also checks the shared-memory ring of `prod-arm.elf` / `cons-arm.elf` on `ipc0`, and `shm rm`. It checks that the headless `quiet-arm.elf` opens no window and writes `/XXX.TXT`, then the keyboard input of a window (`case-arm.elf`), and that `free` shows all arena frames free (56 ARM, 48 Pico 2 RV, 46 WeAct RV when idle) and 0 SD errors. At the end it switches back with `mux off`. |
| 2 | `test-shell.py` | Plain mode. It checks the shell commands: `help`, `uname`, `echo`, `ls`, then `write` / `cat` / `rm` on FAT32. Then the apps: `exec hello-arm.elf` and `wait` (exit `0x100` + ASID, `/HELLO.LOG`), `kill <smp>` (both cores), `spawn prod-arm.elf cons-arm.elf` with `shm` and `kill`, three apps with `kill all`. Then `shm_cpp`, the 14 shared-library test apps (`sa`, `sb`, `sh-cppsh`, `cb`, `shx`, `myl`, `pc` for both ISAs), `vtest` (1 MiB `new[]` / `delete[]` + 1 MiB `.vram_bss`), `ps`, `free` (all frames free; count read from the board), `shm` at `0x61F00000`, an unknown command, and line editing (backspace, Left arrow, Up-arrow history). 44 checks (46 with the optional `huge` apps on the card). `test-shell.py ... --mat` additionally runs four 1000×1000 solvers (`mat-arm`, `mat-riscv`, and the native `smp_mat_clean` and `smp_mat_cpp`; up to 300 s each; raw swap Partition 2 required). |

`test-shell.py` uses the ARM apps `hello-arm vmem-arm prod-arm cons-arm` plus the
native two-thread app `<smp>` of each root; `mux.py --test` uses those and also
`quiet-arm` and `case-arm`. `<smp>` is `smp-arm.elf` on the ARM root and
`smp-riscv.elf` on the RISC-V root (a guest on Core 1 gets no threads). The
scripts choose it from the prompt. With `--root`, `--test` therefore
implies `--all` (Section 7.7). Without
`--root`, those apps must already be on the card.

`mux.py --test` runs first because it waits for the end of the boot, and it
leaves the shell in plain mode, which is what `test-shell.py` expects. Like
`--mux`, the tests need the serial port for themselves: close any other
terminal first. Each script can also be run alone:

```sh
tests/rp2350-unix-mixt/mux.py --test /dev/ttyACM0
tests/rp2350-unix-mixt/test-shell.py /dev/ttyACM0
tests/rp2350-unix-mixt/test-shell.py /dev/ttyACM0 --mat   # include the long solvers
```

### 7.5.1 Quick hardware test route

Prerequisites: the Pico 2 / WeAct board connected over CMSIS-DAP/SWD and
UART0 (USB serial), the microSD card inserted (with the swap partition for
`bigcpp`), and no other program holding the serial port. The scripts
auto-detect the serial device; if needed pass `DEV=/dev/ttyACM0`.

The host test tools are in `tests/rp2350-unix-mixt/`: `mux.py` (split-screen
TUI and the mux/kill/SHM test), `test-shell.py` (shell/FAT32/apps/library
test), `term.py` (plain terminal) and `xfer.py` (push/pull/cmd).

Host tests (no board needed):

```sh
make -C tests/rp2350-unix-mixt/host test
# Host tests: 44 passed, 0 failed (bigcpp included)
```

Board tests (`--root ... --test` builds, flashes if the image changed,
implies `--all` and runs both suites; add `--board weact-rp2350` for the
WeAct):

```sh
./shell.sh --root arm --test
./shell.sh --root riscv --test
./shell.sh --root arm --flash --test     # force a reflash
```

Expected: `mux.py --test` 19/19, `test-shell.py` 48/48, final line
`==> --test: both tests PASS`. The lean boot runs the short self-test and
`bigcpp` (native and guest, cold and cached), then enters the shell.

To test an already-running board without rebuilding or flashing:

```sh
./shell.sh --test     # runs mux.py --test + test-shell.py on the current image
./shell.sh --attach   # interactive shell prompt (term.py)
./shell.sh --mux      # split-screen TUI
```

## 7.6 Files without reflashing

```sh
./shell.sh --push myapp-arm.elf [NAME]   # PC -> SD card (FAT32)
./shell.sh --pull NAME [local]       # SD card -> PC
./shell.sh --cmd "ls"                # one shell command, print the reply
```

`xfer.py` (in `tests/rp2350-unix-mixt/`) uses two shell commands of the
board:
- **push:** `rx NAME SIZE`. It sends the file in 64-byte chunks, each with a
  CRC32 and ACK/NAK retry. The board checks a CRC32 of the whole file before
  it writes it to FAT32.
- **pull:** `tx NAME`, the same way back.
- **cmd:** runs one shell command and prints the reply.

The OS keeps running meanwhile: a pushed app can be run with `exec` at once.

There are three ways to get a file onto the board:

| Way | Reflash? | Notes |
|---|---|---|
| `xfer.py push` (`./shell.sh --push FILE [NAME]`) | no | over the serial line; the card stays in the board; at most the largest free block of the board's SRAM pool per file (`rx` borrows it; `xfer.py` stops above the smaller root's pool from the selected JSON: 128 KB on both boards; the board still answers `RX_ERR` with its real limit) |
| SD card in a PC card reader | no | partition 1 is ordinary FAT32: copy the files, put the card back, reset the board; no size limit |
| built into the firmware (`./shell.sh --root … --app FILE`, Section 7.7) | yes | the way `hello-arm.elf` … `mat-riscv.elf` get there |

Rules for files on the card:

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

## 7.7 Choosing the apps on the SD card: `--all`, `--apps`, `--app`

**By default, `shell.sh` seeds all built-in apps, both `mat` solvers, the
shared-library test apps and their `.lib` fixtures (64 files).** They are
built into the image, and `main.cpp` writes them to FAT32 at every boot:

```sh
./shell.sh --root arm                                   # all seeded files (default)
./shell.sh --root arm --all                             # also bigcpp and its libraries (76 files)
./shell.sh --root arm --apps "hello-arm mat-arm mat-riscv"     # only these built-in apps
./shell.sh --root riscv --app ../myapp-arm.elf              # only your app
./shell.sh --root arm --apps "hello-arm hello-riscv" --app ~/x/a-arm.elf --app ~/x/b-arm.elf
```

- **Default (`APPS=all`)**: all 64 seeded files (`--all` adds `bigcpp-arm.elf` /
  `bigcpp-riscv.elf` and the `bclz`, `bcmath`, `bcsha` libraries for both ISAs: 72):
  - 14 built-in apps: `hello`, `vmem`, `smp`, `prod`, `cons`, `quiet`, `case`
    for both ISAs (7 each);
  - 6 solvers: `mat-arm.elf`/`mat-riscv.elf` (1000×1000; 16 KB stack),
    `smp_mat_clean_arm.elf`/`smp_mat_clean_rv.elf` (portable C) and
    `smp_mat_cpp_arm.elf`/`smp_mat_cpp_rv.elf` (portable C++) two-thread
    parallel block solvers;
  - 2 `shm_cpp` apps: `shm_cpp_prod-arm.elf` / `shm_cpp_cons-riscv.elf`
    (portable C++ shared-memory producer/consumer example);
  - 16 shared-library test apps: `sa`, `sb`, `sh-cppsh`, `cb`, `shx`,
    `myl-fmif-myl1-myl2`, `pc-prov-cons`, `alt` for both ISAs;
  - 26 `.lib` fixtures for both ISAs: `shp`, `shq`, `shc`, `cppsh`, `cbk`,
    `fmif`, `myl1`, `myl2`, `prov`, `cons`, `m`, `alt1`, `alt2`.
  Total: **64 seeded files** (38 apps + 26 libraries, plus `README.TXT`
  written separately). CMake `APPS` names are the case-insensitive file
  stems without `.elf` (e.g. `sa-arm`, `myl-fmif-myl1-myl2-riscv`).
- **`--test` with `--root` implies `--all`**: the board tests run the seeded
  apps. `--test` without `--root` builds nothing; it tests the running board.
- **`--apps "LIST"`** (CMake `APPS`): names of built-in/test apps, separated
  by spaces or commas. Case and the `.elf` extension do not matter. `all`
  means all apps + libraries; `none` seeds no files. An unknown name stops
  the configure step and lists the known names.
- **`--app FILE`** (CMake `EXTRA_APPS`, a `;` list of absolute paths; can be
  repeated): a prebuilt app or library, written to the card under its file
  name. A relative path is taken from the folder `shell.sh` is called from.
  The name is at most 63 characters of letters, digits, `-` and `_`, with one
  dot (`myapp-arm.elf`), and must not duplicate a seeded name or `README.TXT`.
  With the streamed flash cache on, a seeded app file is limited by the
  app store (`app_store_mb × 1024 × 1024`: 1 MB `pico2`, 12 MB
  `weact-rp2350`). Libraries may be
  up to 1 MB. Pushed files are limited by the free pool block (`xfer.py`
  caps at 128 KB on both boards).
- **Only the chosen apps/libraries are compiled** and put in flash. The boot
  log lists the seeded apps under `Installed apps (N):` and their `.lib`
  files alongside them.
- **They are rewritten at every boot.** Files already on the card with
  other names stay until you `rm` them. `rm` takes several names and
  wildcards `*` / `?` (e.g. `rm *.LOG`).
- **`README.TXT`** (a one-line banner) is written at every boot. It is not
  an app.
- **The lean boot does not run the full PSRAM/flash self-test**; the board
  tests are `./shell.sh --test` (`mux.py --test` + `test-shell.py`). The lean boot ends with the `bigcpp` checks when it is on the card
(`--all`); the full self-test code remains in `main.cpp`.
- `shell.sh` always passes `-DAPPS=... -DEXTRA_APPS=...` (`all` and empty
  by default), so a list from an earlier build does not stay in the CMake
  cache. When you call `cmake --preset` yourself, the CMake default is
  `APPS=all`.

## 7.8 Limits of streamed loading

Streaming removes the 256 KB code-staging limit for cached apps, but not
every limit:

- **SCL patch 0007 limits:** `MAX_SECTIONS = 64`, `MAX_SET = 16` (app + at
  most 15 libraries); code must stream into one contiguous final range in
  ascending run-address order (the sorted `.ARM.exidx` is appended at its
  end; no scatter/back-patch); the caller supplies relocation `scratch`
  (≥32 B), `exidx` scratch (8 B per entry, 4-byte aligned) and RAM for
  writable data. The loader is freestanding (no heap), applies only
  supported non-PIC ARM/RISC-V relocations (no GOT/TLS), and does not
  register unwind tables, run constructors or commit/roll back store
  metadata. Sources are random-access `byte_source`s (FAT with one sector
  cache, or a flash-XIP memory view) and must stay valid for later
  symbol/section queries. Loads are serialized.
- **No RAM loader:** an app that cannot be linked into flash does not run.

- **RAM still needed:** cached apps need a globals block in the 24 KB SRAM
  cache region plus heap + stack in the SRAM arena. Defaults: TLB/pool
  arena 224 KB ARM / 192 KB RISC-V `pico2` (56/48 × 4 KB frames idle) and
  224 / 192 KB `weact-rp2350` (56/48), TLB floor 64 KB (16 frames); pools
  160/128 KB (`pico2`), 160/128 KB (`weact-rp2350`); 48 SRAM 2 KB page tables (96 KB); 32 KB swap bitmap; 24 KB cache globals; `max_procs` at most 3 (`pico2`) / 5 (`weact-rp2350`), guest mailbox up to 11, 8 app
  terminals.
- **Store and seeding limits:** `pico2` app store 1 MB at `0x10300000`
  (`flash_data_files=0`); `weact-rp2350` 12 MB at `0x10400000`
  (`flash_data_files=1`, `flash put`/data files enabled). Both have 256
  directory entries (253 usable, two 16 KB copies), 4 KB extents, at most
  48 cached-app entries, one flash copy per running instance, seeded
  `.lib` ≤ 1 MB, seeded app ≤ app-store size (kernel and `rv_sup_xip` must
  fit below the store); `xfer.py --push` ≤128 KB on both
  boards (`rx` borrows the largest free pool block, so it may be
  smaller).
- **Flash/code costs:** cache misses erase/program flash and park Core 1
  per XIP-off sector (up to ~81 ms erase; typed UART can be lost); cached
  code runs XIP from flash (slower on XIP-cache miss than SRAM) and cannot
  run from VRAM.
- **Validation:** Linux host gate 44 passed / 0 failed (including `huge`
  and `bigcpp`). Pico 2 boot self-test with `--all` and the test apps (28 December
  2026): ARM 219 / 0, RISC-V 219 / 0. This tree on µOS++ 8.1 (30 December
  2026), Pico 2 and WeAct: ARM 219 / 0, RISC-V 219 / 0. Earlier, on a WeAct RP2350B (16 MB flash), all four profile/root
  images passed `mux.py --test` 19/19 and `test-shell.py` 48/48. Optional `huge`
  fixture source is in `tests/rp2350-unix-mixt/huge/` (8,000 functions +
  32,768-word table; loaded ~306,944 B ARM / 363,614 B RISC-V; file
  587,388 B / 687,192 B). **It is not in the default 64-file seed, so a
  normal flash does not put it on the board.** Build with
  `make -C tests/rp2350-unix-mixt/huge`, then either copy both `.elf` files
  to the FAT32 SD card root with a card reader (no reflash) or embed them
  with `./shell.sh --app ...` (reflash; changes image-end addresses).
  `--push` is below their size limit (128 KB on both boards).
  `test-shell.py` auto-detects `huge-arm.elf` and runs both `huge` apps
  when present; otherwise those two checks are skipped.

# 8. Folder layout

The detailed component map and build-configuration reference is
[`docs/code_organization_and_build.md`](docs/code_organization_and_build.md),
which also lists the project skills and agent under `.opencode/` (§10).
The short tree below is the orientation view.

```
package.json                pinned xPack tools  ->  xpacks/.bin  (xpm install)
CMakeLists.txt              options, µOS++ packages, the OS image
CMakePresets.json           presets arm / riscv / weact-arm / weact-riscv -> build/{arm,riscv,weact-arm,weact-riscv}
cmake/toolchains/           arm-none-eabi-gcc.cmake, riscv-none-elf-gcc.cmake (from the µOS++ tests)
cmake/board-rp2350-*.cmake  micro-os-plus::board of each root
cmake/guest-apps.cmake      apps, solvers, shared-library fixtures/tests, rv_sup / arm_sup, seed header
cmake/gen-lib-loc.py        localizes libunix/libgcc symbols in .lib fixtures
cmake/seed-apps.py          writes seed_apps*.h
cmake/os-config.cmake       selected os_config*.json -> gen/os_config.h (Section 6.6)
os_config.json              the OS constants for pico2: processes, SRAM pool, stacks, frames, app area, flash
os_config-weact-rp2350.json the OS constants for weact-rp2350 (same schema, 16 MB flash, larger SRAM resources)
scripts/clone-deps.sh       clone + patch procedure (µOS++ and SCL)
scripts/generate.sh         the whole project from GitHub, every command logged (--board pico2|weact, --flash arm|riscv: flash, then the shell)
scripts/format-sdcard.sh    prepares the SD card (FAT32 + 1 GB swap)
patches/                    kernel, ports: applied at each build, except merged/; SCL, elf32, merged/: history (patches/README.md):
patches/micro-os-plus-iii/  the µOS++ patches: 0007-0009 applied, merged/ (0001-0006) history
patches/micro-os-plus-iii-riscv/  the RISC-V port patches (apps in U-mode, stack guard)
patches/SCL-shared-new/     the seven SCL reloc patches (load_no_init, module::used, RISC-V,
                            split code/data, module groups, ext_first lookup order,
                            streamed split-set)
patches/elf32_read_parse-new/  the common-elf-reader patch (THM_JUMP24)
tlb_smmu/                   libtlb_smmu (include/, src/, CMakeLists.txt)
tests/rp2350-unix-lite/     main.cpp (the OS, both roots), fat32, unix_abi.h, unix.ld,
                            libunix/, apps/ (app_elf.ld), apps_rv/, rv_sup/
tests/rp2350-unix-mixt/     elf-app.mk, arm_sup/, shared/, solver/, shm_cpp/, calc/, oper/, tpc/, tpc-split/, cppdemo/, cppeh/,
                            uosapi/, fmap/, big/, bigcpp/, huge/, libs/,
                            root-rv/ (unix_rv.ld, include/),
                            mux.py, xfer.py, term.py, test-shell.py
shell.sh                    build + flash + terminal / board tests
README.md                   this document (PDFs can be generated with docs/build-pdf.sh)
scl-static.md               SCL::static / xip-static instead of SCL::reloc (analysis)
patches.md                  the former local patches to µOS++, SCL and common-elf-reader (upstream since 30 Dec 2026): why, when, how
docs/                       ABSTRACT, ABSTRACT_explained, TLB-SMMU-MIXT, new_app,
                            cpp_apps_design, elf_combinations, psram_flash_apps_design,
                            code_organization_and_build, dynamic_design, libraries,
                            big_code_and_data, figures/, build-pdf.sh
diagrams/                   address-space, tiers, fault-flow, libs, multiapp, flash,
                            overview, pool, sram-arm, sram-rv, sharedlib, crossisa,
                            libsintegration, psram (SVG, some with DOT)
execution_steps_figures/    SVG figures for execution_steps.md
.opencode/skills/           project skills: pico2-unixmixt-dev, unixmixt-portable-app,
                            unixmixt-dyn-dev, unixmixt-docs-and-tests
.opencode/agents/           project agents: unixmixt-app-builder, unixmixt-os-developer
xpacks/                     (not in git) the linked tools
build/xpacks/               (not in git) the µOS++ and SCL clones
build/arm, build/riscv      (not in git) the two builds
```

## 8.1 `tests/rp2350-unix-lite/`: the OS, despite the name

The folder holds **the OS itself**, not an old test. It is the "lite" part
of the original tree (`mmu/tlb_smmu/tests/rp2350-unix-lite`), on which
RP2350-UnixMixt was built, copied with its original name. The build cannot
work without it:

| File / folder | Used by | What it is |
|---|---|---|
| `main.cpp` | `CMakeLists.txt` (both roots) | the OS: shell, process table and SRAM pool, system calls (`g_unix_api`), Core 1 switching, boot self-test |
| `fat32.cpp`, `fat32.h` | `CMakeLists.txt` | the FAT32 driver for SD partition 1 |
| `unix.ld` | `CMakeLists.txt` (ARM root) | the linker script of the ARM root (the RISC-V root uses `tests/rp2350-unix-mixt/root-rv/unix_rv.ld`) |
| `unix_abi.h` | the OS, libunix, the supervisors | the app ABI: the `unix_api_t` table and the argument block |
| `libunix/` | `cmake/guest-apps.cmake`, the example Makefiles (`elf-app.mk`) | the C library of the apps, for both ISAs: `crt0` (`main (argc, argv)`), `printf`, strings, the calls into the OS |
| `apps/*.c`, `apps/ipc_ring.h`, `apps/app_elf.ld` | `cmake/guest-apps.cmake`, the example Makefiles (`app_elf.ld`) | the 7 built-in ARM apps and the `.ELF` app linker script (both ISAs) |
| `apps_rv/*.c` | `cmake/guest-apps.cmake` | the 7 built-in RISC-V apps |
| `rv_sup/` | `cmake/guest-apps.cmake` (ARM root) | the RISC-V guest supervisor (`rv_sup.c`, `rv_entry.S`, `rv_sup.ld`); `rv_bridge.h` gives the mailbox |

The original tree also had `apps/calc.c`, an ARM FPU demo app that was
never part of the normal build (only an optional `make app-calc` target).
It is now an example of its own, `tests/rp2350-unix-mixt/calc/`, with a
`Makefile` like the others.

The example apps in `tests/rp2350-unix-mixt/` (`calc/`, `oper/`, `tpc/`,
`tpc-split/`, `cppdemo/`, `cppeh/`) use this folder as their `SDK`
(`make SDK=...`), through `elf-app.mk`: libunix, `unix_abi.h` and
`apps/app_elf.ld`. The ARM image
also keeps the name: `build/arm/rp2350-unix-lite.elf`.

# 9. Differences from the Makefile build in `mmu/tlb_smmu/tests/` (the original tree)

| | Makefile build | This build |
|---|---|---|
| Kernel and ports | local copies (Desktop), the cortexm and rp2xxx copies via xpacks symlinks | dan-maio's branches and SCL, cloned and patched |
| Board files | Desktop kernel, and the old riscv `test/boards/pico2` | the dan-maio kernel's `tests/platforms/cortexm-pico2`, `riscv-pico2` (the Arm ones identical; on RISC-V, `clocks.cpp` and `uart.hpp` are newer) |
| RISC-V `__ARM_EABI__` workaround | `-D__ARM_EABI__` + `riscv-eabi-compat.h` | not needed: the kernel sets `OS_BARE_METAL` for RISC-V |
| `libtlb_smmu` | `libtlb_smmu.a` / `libtlb_smmu_rv.a`, `--whole-archive` | INTERFACE target, compiled into the image; placed in SRAM by object path |
| Tools | absolute paths in the Makefiles and `shell.sh` | xPacks of `package.json`, in `xpacks/.bin` |
| Build folders | one per clock / SD mode (`build-arm-interactive-250000-spi42`, ...) | one per root/profile (`arm`, `riscv`, `weact-arm`, `weact-riscv`); options reconfigure it |
| Apps | the original tree's own format | `.ELF` relocatable objects, loaded by `scl::reloc` (Section 6.4) |

# 10. When something goes wrong

| Message | Cause | Fix |
|---|---|---|
| `xpacks/.bin/... is missing: run 'xpm install' first.` | tools not installed | `xpm install` |
| `The compiler is ..., not the xPack in .../xpacks/.bin` | an old build folder, or no preset | `cmake --fresh --preset <root>` |
| `... micro-os-plus-iii is missing: run scripts/clone-deps.sh first.` | µOS++ not cloned | `scripts/clone-deps.sh` |
| `WARNING: ... is not built on the pinned commit` | a clone of other commits (e.g. mmu-pico2's `smp` branches) | delete `build/xpacks` and build again |
| `ERROR: the patches in ... do not apply` | a patch in `patches/` changed or added that does not fit the pinned commit | fix the patch (`patches.md`, Section 2), or delete `build/xpacks` if one was changed in place |
| `ERROR: OpenOCD not found` | `xpm install` failed, or a wrong `OPENOCD` | `xpm install`; unset `OPENOCD` |
| `ERROR: flashing failed` + OpenOCD log | probe not connected, or the chip is locked up | check the cable; a rescue reset is part of the next attempt |
| `--mux`: `board did not respond` | another program has the serial port open | close it and try again |

The full handbook of the OS (shell, terminals, OpenOCD, writing apps) is
`docs/TLB-SMMU-MIXT.md`. The overview is `docs/ABSTRACT.md`.
