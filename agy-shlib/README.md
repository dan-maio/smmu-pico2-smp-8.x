---
title: "Agy-ShLib: From Cloning to Running"
subtitle: "Raspberry Pi Pico 2 and WeAct RP2350B (No PSRAM) — PC, QEMU, SD Card, Board, and Every Command (Branch agy-tlb-smmu-symdb-8.x)"
date: "2 January 2027"
---

# 1. What You Can Run, and Where

`Agy-ShLib` loads apps (`.elf`) and shared libraries (`.lib`) from a microSD card. Each library is linked **once** into the Flash, and all apps use that copy.

There are three places to run it, and in each of them three ways:

| | The shell only | All tests, then the shell | One chosen test, then the shell |
|---|---|---|---|
| **PC** (no board; section 4) | There is no shell on the PC | `make -C agy-shlib/tests test` | Section 4.3 |
| **QEMU** (no board, Arm only; section 5) | `make -C agy-shlib/tests qemu-shell` | `qemu-test`, then `qemu-shell` | In the QEMU shell: `run app_work` |
| **Board** (Arm and RISC-V; sections 6 to 8) | Preset `agy-shell-arm` | `-DAGY_BOARD_TEST=ON` | Shell-only firmware, files on the card, `run app_work` |

**If you have no board**, sections 2, 3, 4 and 5 are all you need.

**If you have a board**, do sections 2 and 3, then 6 (the card), 7 (build and flash) and 8 (run).

All commands start in the **main folder of the repository**, unless the text says something else.

---

# 2. Prepare the PC

The commands are for Ubuntu or Debian. Other systems have the same packages under similar names.

```sh
sudo apt update
sudo apt install -y git build-essential g++ make python3 nodejs npm
sudo apt install -y qemu-system-arm                 # for QEMU (section 5)
sudo apt install -y parted dosfstools picocom       # for the card and the board
sudo npm install --global xpm
```

| Program | What it is for |
|---|---|
| `git`, `nodejs`, `npm`, `xpm` | To get the sources and the compilers |
| `g++`, `make`, `python3` | The tests on the PC; Python also makes `libcxx` and the QEMU card |
| `qemu-system-arm` | The emulated board |
| `parted`, `dosfstools` | To format the card |
| `picocom` | The terminal for the board |
| `pandoc`, `typst` | Only to make the PDF files again (section 11) |

The compilers for the board, CMake, Ninja and OpenOCD are **not** taken from the system: section 3 gets the right versions.

---

# 3. Clone and Install

```sh
git clone https://github.com/dan-maio/smmu-pico2-smp-8.x.git mmu-pico2-smp-8.x
cd mmu-pico2-smp-8.x
git checkout agy-tlb-smmu-symdb-8.x

xpm install                  # compilers, CMake, Ninja, OpenOCD -> xpacks/.bin/
./scripts/clone-deps.sh      # µOS++ 8.1 and SCL -> build/xpacks/
```

Both need the network the first time. Check that the tools are there:

```sh
ls xpacks/.bin/{arm-none-eabi-g++,riscv-none-elf-g++,cmake,ninja,openocd}
```

`cmake` in this guide is the one in `xpacks/.bin`. Put that folder first in the path, **once in each new terminal**:

```sh
export PATH="$PWD/xpacks/.bin:$PATH"
```

Run `clone-deps.sh` before the first `make -C agy-shlib/tests`: the tests use its files. CMake runs it by itself.

---

# 4. Run on the PC

## 4.1 What Happens on the PC

The test program runs the real loader, the symbol database, the shell and the memory code **on the PC**. It links the real Arm and RISC-V files and checks every address, but **does not run their code**. The code of the apps runs in QEMU (Arm) and on a board (both).

Four apps (`app_alpha`, `app_beta` and the two `app_mt_cpp`) are also built for the PC itself, and run there.

There is nothing to configure: no CMake, no card, no board.

## 4.2 All Tests

```sh
make -C agy-shlib/tests test
```

The last lines must be:

```text
============================================================
  Agy-ShLib Test Suite: 1844 passed, 0 failed
============================================================
```

A failure is printed as `[FAIL] file:line: text`, and `make` stops with an error.

| Command | What it does |
|---|---|
| `make -C agy-shlib/tests all` | Builds the test program and all modules, Arm and RISC-V, without running |
| `make -C agy-shlib/tests test` | Builds and runs all PC tests |
| `make -C agy-shlib/tests -j8 test` | The same, faster, with 8 jobs |
| `make -C agy-shlib/tests clean` | Removes `build_host/` and `build_qemu/` |

The results of the build are in `agy-shlib/tests/build_host/`: the test program `test_agy_loader`, the PC programs `native_*`, and every `.lib` and `.elf` for both processors.

## 4.3 One Chosen Test

The test program always runs all its tests. It has one argument, the folder of the modules. To read the output of one test only, cut it out:

```sh
cd agy-shlib/tests
./build_host/test_agy_loader build_host | grep '^\[Test'                            # the list
./build_host/test_agy_loader build_host | sed -n '/Test 14 - arm/,/^\[Test 15/p'    # one test
```

One of the four PC apps:

```sh
cd agy-shlib/tests
./build_host/native_alpha
./build_host/native_mt_cpp
```

`app_work` with its library, built by hand for the PC (rc 0 means that all is well):

```sh
cd agy-shlib/tests/modules
g++ -O2 -std=gnu++20 -pthread libwork.cpp app_work.cpp -o ../build_host/work
../build_host/work; echo "rc $?"
```

---

# 5. Run in QEMU

## 5.1 The Emulated Board

QEMU runs the **real Arm files** on an emulated Cortex-M33, with the real MPU, the real FAT32 driver and the real shell. It has one core and no RISC-V: two cores and RISC-V need a board.

| Part | In QEMU |
|---|---|
| Machine | `mps2-an505` (Cortex-M33, one core) |
| SRAM | 512 KB at `0x38000000` |
| Flash store | 3.5 MB at `0x10080000` |
| PSRAM | 8 MB at `0x80000000`, only in the `psram` kind |
| SD card | An image of 8 MB at `0x80800000`: 4 MB FAT32 and 3 MB swap |
| Console | The terminal in which you start it |

There are two kinds. Choose the one that is like your board:

| Kind | Virtual memory | Shared memory | Like |
|---|---|---|---|
| SRAM only | 32 MB | 2 KB | Pico 2, WeAct |
| With PSRAM | 256 MB | 512 KB | RP2350-PiZero |

Each command below builds what it needs, and makes the card image. You configure nothing, and format no card.

## 5.2 The Shell Only

```sh
make -C agy-shlib/tests qemu-shell          # SRAM only
make -C agy-shlib/tests qemu-shell-psram    # with 8 MB PSRAM
```

```text
Interactive Agy-ShLib QEMU shell (SRAM-only). Type 'help' or 'quit'.
agy-qemu:/# 
```

Type `quit` (or `exit`, or `Ctrl-D`) to leave. `Ctrl-A`, then `X`, stops QEMU at any time.

## 5.3 All Tests, Then the Shell

```sh
make -C agy-shlib/tests qemu-test && make -C agy-shlib/tests qemu-shell
```

`qemu-test` runs both kinds, one after the other, and ends by itself:

```text
  QEMU ARM Cortex-M33 Live Suite (SRAM-only): 115 passed, 0 failed
  QEMU ARM Cortex-M33 Live Suite (8 MB PSRAM): 117 passed, 0 failed
```

A failure is printed as `[QEMU FAIL] text`. The shell then starts only if all tests passed; with `;` in place of `&&` it always starts.

## 5.4 One Chosen Test, Then the Shell

The card image already holds **all** Arm modules except `app_static` and `app_vram`, which are only for a board. Start the shell, and run the test that you want:

```sh
make -C agy-shlib/tests qemu-shell
```

```text
agy-qemu:/# spawn -w app_work (libwork)
[wait] pid=1 'app_work-arm.elf' exited rc=0 (35 ms)
agy-qemu:/# spawn -w app_stdcpp
app_stdcpp: 94 checks, 0 failed
[wait] pid=2 'app_stdcpp-arm.elf' exited rc=0 (273 ms)
agy-qemu:/# 
```

In QEMU, `run app_work` prints only what the app prints, and nothing if all is well. **`spawn -w app_work` also shows the result**, `rc`. The names of all tests are in section 10.

To do the same from a script, give the shell its commands on the standard input. Each command must have ended before the next one is sent, so wait between them:

```sh
{ printf 'spawn -w app_work\r'; sleep 5; printf 'quit\r'; } \
  | make -s -C agy-shlib/tests qemu-shell
```

## 5.5 Your Own Card Image

`mk_sdcard_img.py` makes an image from any files. Here with one library and one app:

```sh
cd agy-shlib/tests
make all build_qemu/qemu_shell_sram.elf
python3 qemu/mk_sdcard_img.py build_qemu/my.img \
  build_host/libwork-arm.lib build_host/app_work-arm.elf

qemu-system-arm -M mps2-an505 -nographic -monitor none \
  -semihosting-config enable=on,target=native \
  -kernel build_qemu/qemu_shell_sram.elf \
  -device loader,file=build_qemu/my.img,addr=0x80800000,force-raw=on
```

For the kind with PSRAM, write `qemu_shell_psram.elf` in both places.

| Option | Meaning |
|---|---|
| `-M mps2-an505` | The emulated board |
| `-nographic -monitor none` | The console is your terminal |
| `-semihosting-config enable=on,target=native` | The program can end QEMU, and give it a result |
| `-kernel ...` | The program |
| `-device loader,file=...,addr=0x80800000,force-raw=on` | Puts the card image into memory |

QEMU changes the image only in its memory: what you delete or write is there again at the next start.

---

# 6. Make the SD Card

The board needs a card with **two partitions**. A new card from the shop has only one: format it once.

| Partition | Type | Size | What it holds |
|---|---|---|---|
| 1, `RP2350DATA` | FAT32 (`0x0C`), clusters of 32 KB | The rest of the card | Your `.lib` and `.elf` files, and the symbol database |
| 2 | Raw swap (`0x82`), no file system | 1,024 MB (can be 16 to 1,024) | Pages of virtual memory |

A card of 2 GB or more is right. Do not use exFAT, and do not put a file system on partition 2.

## 6.1 Find the Card

**Formatting erases everything on the device.** Look twice that it is the card and not a disk of the PC. Run `lsblk` without the card, put the card into a USB card reader, and run it again:

```sh
lsblk -o NAME,SIZE,MODEL,RM,MOUNTPOINTS
```

The new line is the card, for example `sdd`, with a 1 under `RM` (removable). In the commands below, **write your own letter in place of `X`**.

The script takes the whole device (`/dev/sdX`, not `/dev/sdX1`), and refuses a device that is not removable. It does not work with names like `/dev/mmcblk0` (the slot of some laptops): use a USB reader.

## 6.2 Format It (Once)

```sh
sudo umount /dev/sdX?                               # if the PC opened it by itself
sudo ./scripts/format-sdcard.sh /dev/sdX 1024
```

It shows the plan and asks. Type `YES` in capitals. At the end it prints the new layout: one partition `vfat RP2350DATA`, and one of 1 GB without a file system.

| | |
|---|---|
| `format-sdcard.sh /dev/sdX` | Swap of 1,024 MB |
| `format-sdcard.sh /dev/sdX 256` | Swap of 256 MB, for a small card |
| macOS | `diskutil list external`, then `sudo ./scripts/format-sdcard.sh /dev/diskN` |

## 6.3 Copy the Files

First build the firmware (section 7.1): the same build makes the files for the card.

```sh
sudo mkdir -p /mnt/rp2350sd
sudo mount /dev/sdX1 /mnt/rp2350sd
sudo cp build/agy-shell-arm/sdcard/*   /mnt/rp2350sd/     # Arm
sudo cp build/agy-shell-riscv/sdcard/* /mnt/rp2350sd/     # RISC-V, if you built it
ls -l /mnt/rp2350sd
sudo umount /mnt/rp2350sd                                 # always, before you take it out
```

- Put the files in the **main folder** of the card. Folders are not searched.
- Arm and RISC-V files can be on the same card: the names end in `-arm` and `-riscv`.
- The eleven files of `sdcard/` are `libdsp`, `libbroker`, `libcompute`, `libcxx`, `app_alpha`, `app_beta`, `app_gamma`, `app_mt_cpp`, `app_mt_cpp2`, `app_prod` and `app_cons`.
- For the firmware with all tests (section 8.2) copy nothing: it writes its files to the card itself.

Put the card into the board **while the board is off**.

## 6.4 The Symbol Database on the Card

At the first start the firmware writes `SYMA_A.IDX`, `SYMA_B.IDX` and `SYMA.LOG` (RISC-V: `SYMR...`) to the card. They say which file has which function. They are made and corrected by the firmware at each start: you can add, change and delete files on the PC. If you delete these three files, they are made again.

You can also make the database on the PC, so that the first start is faster:

```sh
cd /mnt/rp2350sd
sudo python3 <repository>/agy-shlib/tools/mk_symdb.py --isa arm   SYMA_A.IDX *-arm.lib   *-arm.elf
sudo python3 <repository>/agy-shlib/tools/mk_symdb.py --isa riscv SYMR_A.IDX *-riscv.lib *-riscv.elf
```

## 6.5 Check the Card on the Board

At the start the board prints:

```text
[agy] FAT32 mounted on SPI0 microSD
[agy] sym_db (ARM) ready: base=SYMA_A.IDX gen=1 (11 mod: 4 lib, 7 app; ...)
```

| If you see | Do this |
|---|---|
| `tlb_sd_init failed (rc=-10)` | The card does not answer: push it in again, and take the power off, the probe too |
| `warning: no FAT32 card detected` | Format it (6.2). The card must have partition 1 as FAT32 |
| `sym_db is not complete` | The card is full or cannot be read: make room, then `symdb sync` |

---

# 7. Build and Flash the Firmware

## 7.1 Build

Go into `agy-shlib/`. Each build makes the firmware **and** the files for the card.

```sh
cd agy-shlib
cmake --preset agy-shell-arm          # configure
cmake --build --preset agy-shell-arm  # build
```

| Preset | Board | After the start |
|---|---|---|
| `agy-shell-arm` | Pico 2, Arm | The shell |
| `agy-shell-riscv` | Pico 2, RISC-V | The shell |
| `agy-arm` | Pico 2, Arm | Demos, then the shell |
| `agy-riscv` | Pico 2, RISC-V | Demos, then the shell |
| `agy-weact-arm` | WeAct RP2350B, Arm | Demos, then the shell |
| `agy-psram-arm` | RP2350B with 8 MB of PSRAM, Arm | Demos, then the shell |

**WeAct with the other kinds** (16 MB of Flash; the folder after `-B` is your choice):

```sh
# Arm, shell only
cmake --preset agy-weact-arm -B ../build/agy-shell-weact-arm -DAGY_SHELL_ONLY=ON
cmake --build ../build/agy-shell-weact-arm

# RISC-V, shell only
cmake --preset agy-shell-riscv -B ../build/agy-shell-weact-riscv -DBOARD_PROFILE=weact-rp2350
cmake --build ../build/agy-shell-weact-riscv
```

The results are in the main folder of the repository:

| | |
|---|---|
| `build/<preset>/agy-shlib-arm.elf` (or `-riscv.elf`) | The firmware: to the Flash, with OpenOCD |
| `build/<preset>/sdcard/*` | The files for the card |

**Options**, added to the configure line with `-D`:

| Option | Default | Meaning |
|---|---|---|
| `AGY_SHELL_ONLY=ON` | `OFF` | Straight to the shell, no demos. The `agy-shell-...` presets set it |
| `AGY_BOARD_TEST=ON` | `OFF` | Runs all tests at the start, then the shell |
| `BOARD_PROFILE=weact-rp2350` | `pico2` | Flash of 16 MB (WeAct) in place of 4 MB |
| `SYS_KHZ=...` | `250000` | Clock of the processor, in kHz |
| `SD_SPI_MHZ=...` | `25` | Clock of the card, in MHz. Above 12 it is tested at each start: a pattern is written and 64 KB are read, and if one byte is wrong the card runs at 12 MHz. The start text says which one is used: `[agy] SD card at ... MHz` |

If `AGY_SHELL_ONLY` and `AGY_BOARD_TEST` are both on, only the shell starts. CMake keeps an option in the build folder: give each kind its own folder with `-B`, as in section 8.2.

## 7.2 Connect the Board

| | |
|---|---|
| Probe | SWDIO, SWCLK, GND to the board |
| Console | `GP0` (TX) and `GP1` (RX) to the serial port of the probe, or any USB adapter of 3.3 V; 115200 baud |
| Card | `GP16` (MISO), `GP17` (CS), `GP18` (SCK), `GP19` (MOSI), 3.3 V, GND |
| LED | `GP25`, on the board |

Open a terminal and leave it open:

```sh
picocom -b 115200 /dev/ttyACM0      # leave with Ctrl-A, then Ctrl-X
```

If the PC does not allow you to use the probe, install the rules of OpenOCD once, then plug the probe in again:

```sh
sudo cp xpacks/@xpack-dev-tools/openocd/.content/openocd/contrib/60-openocd.rules /etc/udev/rules.d/
sudo udevadm control --reload-rules
```

## 7.3 Flash

**This replaces the program in the Flash of the board.** Run it in the main folder of the repository. Set the first three lines for your firmware and probe; the rest stays as it is.

```sh
ELF=build/agy-shell-arm/agy-shlib-arm.elf     # the firmware
PROBE="0x2e8a 0x000c"                         # Raspberry Pi Debug Probe
SIZE=0x400000                                 # Pico 2, 4 MB; WeAct: 0x1000000

# 1. Rescue reset: also a board that hangs, or runs RISC-V, can be reached
./xpacks/.bin/openocd -f interface/cmsis-dap.cfg \
  -c "cmsis-dap vid_pid $PROBE" -c "adapter speed 2000" \
  -c "set FLASHSIZE $SIZE" -c "set RESCUE 1" \
  -c "gdb port disabled" -c "telnet port disabled" -c "tcl port disabled" \
  -f target/rp2350.cfg -c "init; shutdown"

# 2. Write, verify, start
./xpacks/.bin/openocd -f interface/cmsis-dap.cfg \
  -c "cmsis-dap vid_pid $PROBE" -c "adapter speed 2000" \
  -c "set FLASHSIZE $SIZE" -c "set USE_CORE { cm0 cm1 }" -c "set USE_SMP 0" \
  -c "gdb port disabled" -c "telnet port disabled" -c "tcl port disabled" \
  -f target/rp2350.cfg -c "init" \
  -c "targets rp2350.cm0; halt; mww 0x40120158 0; mww 0x40018004 0x01000000; mww 0x40018004 0; rp2350.cm1 arp_examine" \
  -c "reset init" -c "program $ELF verify" -c "reset run" -c "shutdown"
```

It is right when you see `** Verified OK **`. For RISC-V, OpenOCD may then end with an error (exit code 1), because the chip changes to its other processor: that is normal.

---

# 8. Run on the Board

## 8.1 The Shell Only

```sh
cd agy-shlib
cmake --preset agy-shell-arm && cmake --build --preset agy-shell-arm
# RISC-V: agy-shell-riscv
```

1. Copy `build/agy-shell-arm/sdcard/*` to the card (section 6.3).
2. Flash `build/agy-shell-arm/agy-shlib-arm.elf` (section 7.3).
3. The terminal shows the prompt `agy-arm:/# ` (RISC-V: `agy-riscv:/# `). Type `help`.

With the preset `agy-arm` in place of `agy-shell-arm`, the demos run first (`app_alpha`, `app_beta`, `app_gamma`, `app_alpha` again, `app_mt_cpp`, `app_mt_cpp2`), and then the shell starts.

## 8.2 All Tests, Then the Shell

**By hand.** The card must be formatted and in the board; you copy nothing.

```sh
cd agy-shlib
cmake --preset agy-arm -B ../build/agy-bt-arm -DAGY_BOARD_TEST=ON
cmake --build ../build/agy-bt-arm

# RISC-V
cmake --preset agy-riscv -B ../build/agy-bt-riscv -DAGY_BOARD_TEST=ON
cmake --build ../build/agy-bt-riscv
```

Flash it (section 7.3) with `ELF=build/agy-bt-arm/agy-shlib-arm.elf`. After one to two minutes the terminal shows:

```text
=== Agy-ShLib board test: 84 passed, 0 failed, 3644 B of main stack never used ===
agy-arm:/# 
```

| | Arm | RISC-V |
|---|---|---|
| First start | 84 passed, 0 failed | 83 passed, 0 failed |
| After a restart, if `app_alpha` is still in the Flash | 85 passed, 0 failed | 84 passed, 0 failed |

Each failure is printed as `[test] FAIL`, with the name of the check. Files with the same names on the card are replaced. At the end the firmware **removes the test modules from the card**; the examples and `libcxx` stay, and the shell starts.

**With the script.** It builds, flashes, and reads the result over the probe, without the terminal:

```sh
.claude/skills/agy-shlib/agy-brd.sh pico2 arm          # build, flash, read the result
.claude/skills/agy-shlib/agy-brd.sh pico2 arm reset    # only restart, and read it again
.claude/skills/agy-shlib/agy-brd.sh pico2 arm build    # only build
```

For the WeAct, write `weact` in place of `pico2`. For RISC-V, write `riscv` in place of `arm`.

**Another probe.** The script knows the Debug Probe and the XV-Link of the PiZero. For any other CMSIS-DAP probe, give its two numbers from `lsusb`:

```sh
PROBE="0x1993 0x2021" QUIRK=enable .claude/skills/agy-shlib/agy-brd.sh pico2 arm
```

A WCH-Link in CMSIS-DAP mode is `PROBE="0x1a86 0x8011"`, without `QUIRK`. It is slow: the flash and the verify take 3 to 4 minutes.

`QUIRK=enable` is for older probes. Use it if the flash stops with `Failed to write memory`, always at the end of a block.

## 8.3 One Chosen Test, Then the Shell

There is no firmware for one test alone. You use the **shell-only firmware**, put the test on the card, and start it by its name. Here with `app_work`, which needs `libwork`:

```sh
# 1. Build all test modules, for both processors
make -C agy-shlib/tests all

# 2. Copy the app AND its libraries (table in section 10) to the card
sudo mount /dev/sdX1 /mnt/rp2350sd
sudo cp agy-shlib/tests/build_host/app_work-arm.elf \
        agy-shlib/tests/build_host/libwork-arm.lib /mnt/rp2350sd/
sudo umount /mnt/rp2350sd
```

3. Put the card into the board, and start it with the shell-only firmware (section 8.1). If that firmware is still in the Flash, you do not flash again.
4. Run the test in the shell:

```text
agy-arm:/# run app_work (libwork)
[agy] running 'app_work-arm.elf' (COLD LINK, 1 shlib(s) attached)
[agy] 'app_work-arm.elf' exited with rc=0 (.. ms)
agy-arm:/# 
```

**`rc=0` means that the test passed.** Another number is the check that failed: look for it in the source of the app. Run it again, and you see `WARM CACHE HIT`: nothing is linked a second time.

5. If you want, remove it: `rm app_work-arm.elf` and `rm libwork-arm.lib`.

`app_static` and `app_vram` are built only for the firmware with all tests. After section 8.2 they are, like all others, in `build/agy-bt-arm/test-modules/`.

---

# 9. The Shell: All Commands

The same commands work on the board and in QEMU. Type `help` to see this:

```text
Agy-ShLib Interactive Shell Commands:
  ls [pattern]           List files on microSD FAT32 (optional * / ? glob)
  rm <name | pattern>    Delete file(s) from microSD (exact name, *, *.elf, ...)
  run <app> [p1 ...] [(lib1, ...)]  Load & run app with main() params p1..pn and
                         optional shared libs in () (e.g. 'run app_work p1 (libwork)')
  run -p <app> ...       The same, and print the addresses and caches of the app and its libs
  <app> [p1 ...] [(lib1, ...)]      Shorthand for 'run <app> ...' when <app> is on SD
  spawn [-w] [-p] <a1> [a2 ...]     Launch apps concurrently in background (-w: wait,
                         -p: print addresses and caches);
                         use ';' for per-app params: 'spawn a1 p1 (l1) ; a2 p2'
  wait [pid | all]       Wait for background spawned job(s) to finish
  kill <pid|name|all>    Signal background job(s) to stop (agy_should_stop())
  demo [-p] [app1 app2]  Concurrent two-app demo (default: app_alpha + app_beta)
  ps                     List active & background jobs (PID, ASID, state, libs)
  libs                   List single-copy Flash XIP shared libs & SRAM veneers
  shm [rm <name>|clear]  Inspect or manage Direct Shared RAM & Virtual TLB SHM
  symdb [cmd]            SD symbol DB: status | dump | find <sym> | sync [--crc] | compact | rebuild
  mem                    Show SRAM, PSRAM, tiered swap, Flash XIP, and loader stats
  flash-clear            Erase persistent Flash XIP store & reset loader cache
  clear                  Clear terminal screen
  help                   Show this help message
```

## 9.1 How a Line Is Read

```text
run  app_work  p1 p2  (libwork, libvar)
     |         |      |
     |         |      the libraries to search first
     |         what main() gets: argv[1], argv[2]
     the app: without "-arm.elf" or "-riscv.elf"
```

- The word `run` can be left out: `app_work (libwork)`.
- The libraries in `( )` are only a help, and make the first start faster. Without them the loader finds the libraries itself, through the symbol database.
- On the board, the arrows up and down bring back old lines, `Ctrl-C` empties the line, and `Ctrl-L` clears the screen.

## 9.2 Files

| Command | Example | What it does |
|---|---|---|
| `ls [pattern]` | `ls`, `ls *.lib`, `ls app_w*` | Lists the files. `[LIB]`, `[APP]` or `[FILE]`, size, name |
| `rm <name or pattern>` | `rm app_work-arm.elf`, `rm *.elf` | Deletes files. **`rm *` deletes all files of the card, and does not ask** |

## 9.3 Running Apps

| Command | Example | What it does |
|---|---|---|
| `run <app> [p1 ...] [(libs)]` | `run app_alpha` | Runs one app, and waits for its end |
| `run -p <app> ...` | `run -p app_work` | The same, and first prints where the app and its libraries are (section 9.4). Also `demo -p` and `spawn -p` |
| `demo [app1 app2]` | `demo app_var app_var2` | Runs two apps at the same time, and waits. Without names: `app_alpha` and `app_beta` |
| `spawn <a1> [<a2> ...]` | `spawn app_alpha app_beta` | Starts up to 16 apps in the background; the prompt comes back at once |
| `spawn -w ...` | `spawn -w app_work (libwork)` | The same, but waits, and shows `rc` of each |
| `spawn <a1> p1 (libs) ; <a2> p2` | `spawn app_prod --count 64 ; app_cons --count 64` | Each app with its own parameters: put `;` between them |
| `ps` | | The apps that run: `PID ASID STATE LIBS CODE_XIP NAME` |
| `wait [pid or all]` | `wait 3` | Waits for apps in the background. `Ctrl-C` ends the waiting, not the app |
| `kill <pid, name or all>` | `kill app_prod` | Asks the app to stop. The app must look at `agy_should_stop()` |

Without `;`, all words are names of apps. But if one word after the first app begins with `-`, the line is **one** app with its parameters: `spawn app_prod --forever --seg live_r`.

The result of an app that ended in the background is printed before the next command: `[bg] pid=3 'app_prod-arm.elf' exited rc=0 (695 ms)`.

## 9.4 Addresses and Caches: the Option `-p`

`run -p`, `demo -p` and `spawn -p` (also `spawn -w -p`) print, when the loader has finished and before the app starts, where each app and each library is. Without `-p` nothing more is printed.

Put `-p` **before** the name of the app. What is after the name goes to the app. The short form without `run` has no `-p`.

```text
agy-qemu:/# run -p app_var_big
[load] app app_var_big-arm.elf: Flash cache hit
    code   Flash 0x10088000, 248 bytes (real = virtual)
    data   none
    data used by libs: virtual 0x61EFD000, 12288 bytes
           0x61EFD000..0x61EFDFFF real SRAM 0x38040000
           0x61EFE000..0x61EFFFFF real Flash 0x1008B000, goes to the SRAM at its first use
[load] lib libvar-arm.lib: Flash cache hit
    code   Flash 0x10083000, 128 bytes (real = virtual)
    data   virtual 0x61B01000, 4096 bytes
           0x61B01000..0x61B01FFF real SRAM 0x3803F000
[load] caches used by this load:
    Flash, linked copies    2 of 2 found
    SD card sectors         4 KB in SRAM: 96 found, 53 read from the card
    symbol database         0 of 0 names found
  caches used when it runs:
    software TLB            32 entries for each core, for virtual data
```

| Line | What it says |
|---|---|
| `linked now` / `Flash cache hit` | It was linked during this load / the linked copy of an earlier load is used |
| `code` | The code and the constants. They run **from the Flash**, and are not copied to the SRAM or the PSRAM. The real address is also the virtual one |
| `data` of an app | Its variables, in the SRAM. Real address = virtual address |
| `data` of a library | Its variables. All apps see them at the same **virtual** address (from `0x61B01000`), but each app has its own **real** pages of 4 KB |
| `data used by libs` | Variables of the app that a library uses by name: also virtual |
| `goes to the SRAM at its first use` | No app has used this page yet: its first values are still in the Flash |
| `SD card sectors` | The cache for reading files: 4 KB in SRAM on this board. `found` = in the cache |
| `symbol database` | Names of functions that were looked up to find the library |
| `XIP cache of the chip` | 16 KB of hardware, only on the board |

The real address of a virtual page is the one at this moment. When the SRAM is full, a page can go to the swap and come back to another address; the virtual address stays.

## 9.5 Several Apps at a Time: `[pid app_name]`

When more than one app runs, the firmware puts `[pid app_name]` in front of **each line** that an app prints, so you can see which app it comes from. You do not change anything in the app.

```text
agy-qemu:/# demo app_lines app_lines
[16 app_lines] line 0
[17 app_lines] line 0
[16 app_lines]  in pieces, 0.00
[17 app_lines]  in pieces, 0.00
```

- **One app alone** prints as always, without the mark. If a second app starts, the lines of both are marked from then on, each until its app ends.
- The pid is the one that `ps`, `wait` and `kill` use. `-arm.elf` and `-riscv.elf` are left out of the name.
- Each print goes out in one piece. If an app prints a line in several pieces, and another app prints between them, the next piece begins on a new line with its own mark, as above. To keep a line whole, print it with one `printf`.
- What a library prints has the mark of the app that called it. The text of the shell itself has no mark.

`spawn -w app_lines app_lines` shows it; the tests on the PC, in QEMU and on the board check it.

## 9.6 Looking Inside

| Command | What it shows or does |
|---|---|
| `libs` | The libraries in the Flash, how many apps use each, and the slots for the functions of the apps |
| `mem` (or `status`) | SRAM, PSRAM, swap, Flash store, and what the loader did |
| `shm` | The memory that apps share (2 KB in the SRAM here) and its named parts |
| `shm rm <name>`, `shm clear` | Removes one name, or all. An app that still uses the part keeps it until its end |
| `flash-clear` | Erases the linked copies in the Flash. Refused while an app runs |
| `clear`, `help` (or `?`) | Empties the screen; shows the help |
| `quit`, `exit` | Only in QEMU: ends it |

## 9.7 The Symbol Database

| Command | What it does |
|---|---|
| `symdb` (or `symdb status`) | The file in use, how many modules and symbols, and `State: complete` or `NOT COMPLETE` |
| `symdb find <symbol>` | Which files have this function or variable (up to 16). For C++ give the mangled name: `symdb find _ZN4work5callsEv` |
| `symdb dump` (or `list`, `show`) | Everything, 30 lines at a time: `Enter` or space goes on, `q` ends |
| `symdb sync` | Looks for files that are new, changed or gone |
| `symdb sync --crc` | The same, and reads every file: for a file that was replaced by one of the same size |
| `symdb compact` | Puts the changes of the log into a new index file |
| `symdb rebuild` | Makes the database again from all files |

## 9.8 A Session to Try

Two apps that talk through shared memory (output from QEMU):

```text
agy-qemu:/# spawn -w app_prod --count 64 ; app_cons --count 64 --unlink
[app_cons] seg='ipc_ring' recv=64/64 errs=0 cores=(P:0->C:0) shm=2 KB
[app_prod] seg='ipc_ring' sent=64 core=0 shm=2 KB
[wait] pid=1 'app_prod-arm.elf' exited rc=0 (11 ms)
[wait] pid=2 'app_cons-arm.elf' exited rc=0 (6 ms)
agy-qemu:/# spawn app_prod --forever --seg live_r
agy-qemu:/# ps
agy-qemu:/# shm
agy-qemu:/# kill app_prod
agy-qemu:/# wait
agy-qemu:/# shm rm live_r
```

| Parameter | `app_prod` | `app_cons` | Meaning |
|---|:---:|:---:|---|
| `--count N` | yes | yes | How many messages (default 32) |
| `--seg NAME` | yes | yes | Name of the shared part (default `ipc_ring`) |
| `--forever` | yes | yes | Until `kill` |
| `--unlink` | yes | yes | Remove the name at the end |
| `--sleep MS` | yes | no | Wait between two messages |

---

# 10. The Tests by Name

Copy the app **and** its libraries to the card, all for the same processor. In QEMU they are already there.

| Type this | Libraries to copy | What it tests |
|---|---|---|
| `run app_alpha`, `app_beta`, `app_gamma` | `libdsp` | Virtual calls in both directions; one copy for three apps |
| `run app_mt_cpp`, `app_mt_cpp2` | `libbroker`, `libcompute` | Templates, threads, exceptions, a library that uses another |
| `run app_work (libwork)` | `libwork` | The example of `cpp-agy.md`: virtual call, exception, two threads |
| `run app_var`, `app_var2`, `app_var_big` | `libvar` | A library reads and changes a variable of the app |
| `run app_var_sec` | `libvar` | **Must be refused:** `failed: data_import app_var` |
| `demo app_lines app_lines` | none | `[pid app_name]` in front of each line (9.5) |
| `run app_rtti` | `librtti` | `dynamic_cast` and `catch` between app and library |
| `run app_pair`, `app_pair2` | `libpair_a`, `libpair_b`, `libpair_c` | Three libraries that need each other |
| `run app_many` | `libmany_00` to `libmany_31` | 32 libraries in one app |
| `run app_kinds`, `app_kinds2`, `app_kinds3` | `libkinds`, `libkinds2` | Every kind of symbol, from the app to the library and back |
| `spawn -w app_kinds ; app_kinds2 ; app_kinds3` | the same two | Three apps at once; each library is in the Flash once |
| `run app_dup (libdup_a)`, or `(libdup_b)` | `libdup_a`, `libdup_b` | The same function in two libraries. Returns 1 or 2, the library that was used |
| `run app_cxx1`, `app_cxx2` | `libwords`, `libcxx` | The standard C++ library: 60 checks |
| `run app_stdcpp` | `libwords`, `libcxx` | `std::async`, `std::future`, `thread_local`: 94 checks |
| `spawn -w app_prod ; app_cons --unlink` | none | Shared memory between two apps |
| `run app_static` (board only) | none | Static objects wanted by three threads at once |
| `run app_vram` (board only) | none | 1 MB of virtual memory |
| `demo app_var app_var2` | `libvar` | Two apps at once, each with its own variable |
| `demo app_cxx1 app_cxx2` | `libwords`, `libcxx` | Two apps at once on one `libcxx` |

What each test proves, and how to write your own: [`cpp-agy.md`](docs/cpp-agy.md), sections 1 to 8 and 12. How to build apps and libraries for every kind of symbol: section 13.

---

# 11. If Something Goes Wrong

| You see | Reason, and what to do |
|---|---|
| `Expected xPack toolchain in .../xpacks/.bin` | Run `xpm install`, and configure with `--preset` |
| `scripts/clone-deps.sh failed` | No network. Run `./scripts/clone-deps.sh` again |
| `make`: a file in `build/xpacks` is missing | Run `./scripts/clone-deps.sh` first |
| `load '...' failed: io_error` | The app is not on the card: `ls`. For the board, the name must end in `-arm.elf` or `-riscv.elf` |
| `load '...' failed: symbol_not_found <name>` | The library that has it is not on the card. `symdb find <name>` |
| `load '...' failed: data_import <name>` | The app was built without `-fdata-sections` and `ld/agy_app_rel.ld` |
| `'...' was not named, found on the card` | Not an error: you wrote `( )`, and this library was not in it |
| `warning: 'NAME' in 'libA' and 'libB'` | Two libraries have this name, and one was taken. To choose: `run APP (libA)`. [`cpp-agy.md`](docs/cpp-agy.md), section 13.7 |
| `load '...' failed: duplicate_symbol <name>` | The app and one of its libraries both define it. Rename one, or make it `static` |
| Nothing in the terminal | Is it the right `/dev/ttyACM`? 115200? Press `Enter` |
| OpenOCD does not find the board | Is the probe in? Run command 1 (rescue) again |
| Old files seem to be used | `symdb sync --crc`, then `flash-clear` |

To make this PDF again:

```sh
pandoc agy-shlib/README.md -o agy-shlib/README.pdf --from=markdown --pdf-engine=typst \
  --template=docs/pdf-style.typ --toc --toc-depth=2 --resource-path="agy-shlib:."
```

---

# 12. This Project, and the Other Documents

The other documents are in `agy-shlib/docs/`.

| | Pico 2 | WeAct RP2350B |
|---|---|---|
| Flash, and store for linked copies | 4 MB, 3.5 MB | 16 MB, 15.5 MB |
| SRAM for apps, Arm | 256 KB (64 pages of 4 KB) | 256 KB |
| SRAM for apps, RISC-V | 228 KB (57 pages) | 228 KB |
| Virtual memory | 32 MB | 32 MB |
| Memory shared by apps (`shm`) | 2 KB | 2 KB |

The preset `agy-psram-arm` is for a board with 8 MB of PSRAM: 352 KB of SRAM for apps, 256 MB of virtual memory, 512 KB to share.

For the Waveshare RP2350-PiZero, use the other project, `cortex-m33-pico2-smp-8.x`, on the same branch.

| Document | What for |
|---|---|
| [`agy-readme.md`](docs/agy-readme.md) ([PDF](docs/agy-readme.pdf)) | All commands, short |
| [`readme-agy-shared.md`](docs/readme-agy-shared.md) ([PDF](docs/readme-agy-shared.pdf)) | Build and boot in detail; rules for your own modules |
| [`cpp-agy.md`](docs/cpp-agy.md) ([PDF](docs/cpp-agy.pdf)) | How to write a C++ test; limits; tables of all tests |
| [`aby-summary.md`](docs/aby-summary.md) ([PDF](docs/aby-summary.pdf)) | What it is, and why, in plain words |
| [`agy-shared-lib.md`](docs/agy-shared-lib.md) ([PDF](docs/agy-shared-lib.pdf)) | The design of the loader |
| [`agy-sym-db.md`](docs/agy-sym-db.md) ([PDF](docs/agy-sym-db.pdf)) | The symbol database |
| [`agy-spawn.md`](docs/agy-spawn.md) ([PDF](docs/agy-spawn.pdf)) | `spawn`, `wait`, `kill` and shared memory |
