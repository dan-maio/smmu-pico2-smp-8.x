---
name: board-test
description: Flash the PiZero (cortex-m33-pico2), Pico 2 or WeAct (mmu-pico2) RP2350 board over SWD and read the boot self-test counters (pass/fail/skip), without the serial port. Use for every board test run of these repos.
---

# Board test (PiZero, Pico 2, WeAct)

## Before every run (each one cost the user hours on 2026-12-28)

1. **Ask which boards are on** when the user has not just said it. A board that
   was on an hour ago may be off; the Pico 2 and the WeAct share one probe.
2. **One run per board.** `pgrep -fa brd.sh` first; stop your own old runs by
   PID. Two runs on one probe make "Programming Failed".
3. **Analyse first, flash second.** Read the code (and the datasheet,
   `~/Downloads/PICO2/docs/rp2350-datasheet.pdf`) until you can say what the
   run will show; build all presets and fix every error/warning before
   flashing. Write the expected counts down (table below + the new checks).
4. **Hands off the probe while a run goes.** No SWD reset, no openocd read,
   no killing brd.sh mid-poll: it breaks Core 1 (a HARDFAULT on core 1, PC=0)
   and spoils the run. Read state only after FINAL or when it is stuck.
5. **Stop after 2 failed runs**: report what is proven and ask.
5b. **A change in a shared repo needs every board of that repo**: mmu-pico2
   code runs on the Pico 2 and the WeAct; say so instead of "not affected".
5c. **To queue a run after another**, wait with an anchored pattern:
   `while pgrep -f "^/bin/bash $HOME/.claude/skills/board-test/brd.sh" >/dev/null; do sleep 5; done`.
   A plain `pgrep -f brd.sh` matches the waiting shell itself: it never ends.
5d. **Check the disassembly before flashing new low-level code**: `objdump -d`
   for the instructions you expect (amo, csr) and for calls to itself. A
   `__atomic_*` builtin in code built without A (`rv_sup`, the apps) is a
   call of `__atomic_*_4`, so a function named that calls itself for ever.
6. Never blame the hardware without proof: find the cause in the code (the
   "SD card" failures were a reset in the middle of a card transfer, fixed in
   `backend_sdcard.cpp`).

## Scripts (persistent; never only in /tmp)

- `brd.sh <pizero|weact|pico2> <arm|riscv>`: builds like `shell.sh --all` (with
  the test apps the self-test needs, via EXTRA_APPS), checks the flash size
  (PiZero/WeAct 16 MB, Pico 2 4 MB), flashes with 3 tries, then polls the
  counters every 10 s until unchanged for 150 s. Always builds (incremental);
  `NOFLASH=1`: only poll; `BUILDONLY=1`: only build (check every image of a
  change without a board). Run it in the background; a read of 4008636142
  (0xEEEEEEEE) is a bad SWD read, not a count. Its FINAL also comes when a
  check hangs: compare the count with the expected one.
- `rvread.tcl`: the RISC-V root's counters through the Debug Module (env VIDPID PASS FAIL SKIP).
- `rvpc.tcl`: halt each hart, print pc/GPRs, resume (stuck board only).
- `rvcsr.tcl`: hart 1's CSRs (dpc, mcause, mepc, mtval, pmpcfg/pmpaddr)
  through the program buffer; abstract CSR reads give err2. Stuck board only.
- `rvdump.sh`, `rvwords.sh`: SRAM dumps over SWD.
- `ptycmd.py CMD...` / `ptyread.py [SEC]`: only when the user runs `mux.py --pty`: type into the shell PTY `/tmp/rp2350-root`, read the app PTYs `/tmp/rp2350-tty<N>`; everything goes to `/tmp/claude-1000/board-shell.log` for the user to `tail -f`. Never `tty.setraw` a PTY: it flushes unread output.
- `doccheck.py REPO`: backticked paths/names in the docs that the code no
  longer has (wildcards, build outputs, pico-sdk and example names are false
  positives).

| Board | Repo | Probe VID:PID | Serial (user's!) | `--all` + test apps, 2026-12-28 |
|---|---|---|---|---|
| PiZero (PSRAM) | ~/Downloads/cortex-m33/cortex-m33-pico2 | 0416:5951 | XV-Link, ttyACM0 or 1 | ARM 471/0/1, RISC-V 469/0/4 |
| Pico 2 (4 MB) | ~/Downloads/PICO2/mmu-pico2 | 2e8a:000c | Debug Probe, ttyACM0 or 1 | ARM 219/0, RISC-V 219/0 |
| WeAct (16 MB) | ~/Downloads/PICO2/mmu-pico2 | 2e8a:000c | Debug Probe, ttyACM0 or 1 | ARM 219/0, RISC-V 219/0 |
| PiZero, µOS++ 8.1 | ~/Downloads/cortex-m33/cortex-m33-pico2-smp-8.x (`REPO=`) | 0416:5951 | as above | ARM 471/0/1, RISC-V 469/0/4 (2027-01-02, no patches) |
| Pico 2, µOS++ 8.1 | ~/Downloads/PICO2/mmu-pico2-smp-8.x (`REPO=`) | 2e8a:000c | as above | ARM 219/0, RISC-V 219/0 (2027-01-02, no patches) |
| WeAct, µOS++ 8.1 | ~/Downloads/PICO2/mmu-pico2-smp-8.x (`REPO=`) | 2e8a:000c | as above | ARM 219/0, RISC-V 219/0 (2027-01-02, no patches) |

`brd.sh` uses the project it is started from: `REPO=<folder>` if given, else the
project of the current folder, else the one the script is in. It prints it
(`project: ...`: check it before the flash), refuses a board of the other
project, and stops when it finds none. `~/.claude/skills/board-test/brd.sh` is in
no project: run it from inside one, or give `REPO=`.

The first three rows are from 068b7b2 / e392e40, the 8.1 rows with the race fix. **A count below the table with fail 0 is a
hang in the next check, not a pass** (the WeAct "218" was `guard amo c` hung):
never record it as a pass.

The ttyACM numbers follow the USB plug order: `ls -l /dev/serial/by-id/`
(opens nothing). If the user's terminal is silent while the counters move,
read UART0 over SWD (`rvwords.sh "<VIDPID>" 0x40070018 7`: FR, ILPR, IBRD,
FBRD, LCR_H, CR; GPIO0/1 CTRL at 0x40028004/0C = 2; pads 0x40038004):
right values = the link or the terminal, not the firmware.

**When the user's folder is on another branch** (since 2027-01-02 both are on
`agy-tlb-smmu-symdb-8.x`, with other work in progress), do not switch it: clone
the branch to test from the local `origin` into the scratchpad, `xpm install`, and
run `REPO=<copy> brd.sh ...`. To commit there, push to that `origin`, then update
the folder's branch with `git fetch origin smp-8.1:smp-8.1`, which leaves the
checked-out files alone. Faster: `git worktree add <scratchpad>/<name> smp-8.1`, a link
to the project's `xpacks`, a copy of its `build/xpacks` (only if both branches have the same
pins in `scripts/clone-deps.sh`), then `REPO=<worktree>`. Remove it after the run with
`git worktree remove --force`. Never two builds in one tree at the same time.

**A bad read starts the last 150 s again.** With several lines of `pass=4008636142`
the FINAL line can come 10 minutes after the last check (WeAct, RISC-V, 2027-01-02).
It is not a hang: compare the good lines with the expected count, and wait.

**`WRONG BOARD (0 sectors ...)`** is a chip that does not answer, not another board:
the power is off, or the probe is on the other board. One OpenOCD `init; shutdown`
with `set RESCUE 1` shows it (`SWD DPIDR 0x4c013477` is good). Nothing was flashed.

**Times** (2027-01-01): a run takes about 12 minutes on the PiZero and 8 on the
Pico 2, the flashing (1 to 3 minutes) and the last 150 s included. Build both
ISAs before the first flash. Arm and then RISC-V, in that order, needed no power
cycle on either board: the image in the flash sets the mode.

**After the agy tests on the PiZero** the first run of this OS can fail one check,
`flash: the store is consistent` (Arm 470 / 1): the agy flash store begins lower and
can write over both directories of this OS's store at `0x10400000`; the UART then
says `flash check: no valid directory copy`. The run makes a new directory, and the
next one passes (2027-01-01 and 02). Say so before the run. Any other
failed check is a real one: read `g_first_fail` and `g_last_fail`.

**Host tests of the two projects: one after the other.** At the same time two
`shm_cpp` tests failed in one of them, and alone they passed (2027-01-01).

Test only the tree the user means (the one just worked on): no other repo in the same queue without asking. The two probes can run at once. Never open the serial ports unless the user
says so. A no-PSRAM board ends at its count and waits in the shell: not a hang.

## When a run fails or stops short

- ARM root: read `g_current_check`, `g_first_fail`, `g_last_fail` (160-byte
  char arrays, `read_memory <addr> 8 160`, addresses from `arm-none-eabi-nm`).
  **`g_current_check` is the last *finished* check: a hang is in the next one**
  (find it in the source right after that message). `g_panic_msg`: a fault report.
- Core 1 that cannot be halted = it is stuck inside one instruction (an AMO
  whose exclusive write never succeeds, e.g. on PSRAM). On the ARM root,
  `cm1` that cannot even be *examined* ("Failed to read memory at
  0xe000ed00") is usually Core 1 running a RISC-V guest (ARCHSEL): use
  `set USE_CORE { cm0 }` for Core 0 and `rvpc.tcl` for hart 1.
- Hand-written OpenOCD: `cmsis-dap vid_pid 0x0416 0x5951` (two words, not
  `0416:5951`); `PATH=<repo>/xpacks/.bin:$PATH`; `reg pc` prints nothing in
  `-c` scripts: use `echo [get_reg lr]` and `echo [read_memory A 32 N]`.
  Static symbols are mangled (`_ZL10s_nmemstat`): `nm -C`, or grep loosely.
- **Core 0 parked in `_Exit` (`b .` after `bkpt 0xab`) = the system ended**,
  not a hang: dump the PSP stack (`read_memory <psp> 32 48`) and
  `addr2line` the 0x100xxxxx words to find the caller (2026-12-30:
  `abort` <- out-of-memory hook <- `new (std::nothrow)` in `memstat`).
  The board keeps its RAM: read the heap and tables before reflashing.
- The 32 KB OS heap (ARM root) is close to full (~26 KB used at the end of
  `--all`): `application_free_store` words 3..8 = total, allocated, free,
  allocated chunks, free chunks, max allocated. A test that fails only on a
  bigger kernel object (µOS++ 8.1: thread +12 B) is usually this heap.
- A stop seen once and not again (8.x ARM at 190, 2026-12-30): note it,
  and next time read `g_current_check` and the PCs before anything else.
- `tlb_sd_init failed (rc=-10/-11)` before 2026-12-28 builds: reset in the
  middle of a card transfer; fixed since (CMD12, wait, retry).

- `Error connecting DP: cannot read IDR`: no chip answers. Check that the board
  is on and wired to this probe; if it is, re-plug **the probe itself**, a power
  cycle of the board is not enough (Pico 2, 2026-12-31).
- `unable to find a matching CMSIS-DAP device`: the probe is not on USB
  (`lsusb`: `0416:5951` XV-Link, `2e8a:000c` Debug Probe).
- `error submitting USB read` after an OpenOCD was killed: the probe is left in
  a bad state; one plain `init; shutdown` run of OpenOCD clears it.
- `Failed to read memory at 0xe000ed00` on both cores: the chip runs RISC-V. The
  image in the flash decides the mode, not a power cycle; `brd.sh` handles both.
- Start OpenOCD with its input from `/dev/null`. An image that uses semihosting
  without opening its console writes to OpenOCD's standard input, and blocks for
  ever when nothing reads it (the µOS++ `rtos-apis` hang, 2026-12-31).
- After the tests of the µOS++ suite the board holds a test program, not this
  OS: flash it again before looking for a fault.

## Changes made on another host (e.g. the macOS test, 2026-12-29)

- Diff each file against `HEAD` first: the copy may be older than the repo.
- Look for the same code in the other repo (cortex-m33-pico2 vs mmu-pico2):
  a bug fixed in one is usually in both.
- A tool added to `package.json` changes every host's build (`xpacks/.bin`
  comes first in PATH): `xpm install`, then `BUILDONLY=1` for all six
  images and one fresh configure (`cmake --preset X -B <scratch>`).
- The boards here always have a flash code cache and a formatted card:
  "first run on a new board" paths are never exercised by these runs.

## Dependency changes (µOS++, SCL) before they go upstream

The dependencies are pinned commits on dan-maio's GitHub (clone-deps.sh,
patches.md Section 0). In the smp-8.x trees (cortex-m33-pico2-smp-8.x, mmu-pico2-smp-8.x; µOS++ 8.1) no patch is
applied since 1 January 2027: µOS++ holds them all, and the files in
`patches/<package>/merged/` are history (`patches/README.md`). There, a new change
can be tried as a new file `patches/<package>/<name>.patch`, applied at the next
build, and `REPO=<that tree> brd.sh` tests it. When µOS++ takes a patch in, its
file moves to `merged/` in the same commit as the new pin; then rename
`build/xpacks`, build all six images and compare them with the old ones (step 4
below): the same bytes need no new board run. To test
a change to them without touching the repos:
1. clone the dependency repos into the scratchpad, commit the change there,
   add `<name>.git` symlinks;
2. a scratch copy of the project (`git clone <repo>`, `xpm install`), then
   `UOS_GIT_BASE=file://<dir> UOS_*_COMMIT=<new> SCL_COMMIT=<new> scripts/clone-deps.sh`;
3. `REPO=<copy> BUILDONLY=1 brd.sh ...` for all six images, the host gate
   (`make -C tests/rp2350-unix-mixt/host test`, 44/44), then
   `REPO=<copy> brd.sh` on the boards that are on;
4. after the push and the new pins, compare the real images with the
   tested ones: `objcopy -O binary` + md5 (arm-none-eabi-objcopy for the Arm
   ELFs, riscv-none-elf-objcopy for the RISC-V ones: each refuses the other's, and
   then nothing was compared; the ELFs themselves differ in debug paths). Build
   the old and the new tree at the same path, with fresh clones.
A submodule pointer must name a commit that exists on GitHub.

## After the code changes: the docs

Sizes (`rv_sup`, `rv_sup_xip`, `arm_sup`), memory maps (`.data`, `.bss`, heap,
stacks from `nm`/`objdump -h` of every preset), image ends, test counts and
the patch lists change with the code: update them from the final builds and
runs, in both repos, including `docs/summary.md`; run `doccheck.py`; rebuild
only the PDFs whose `.md` changed (command in the user's memory).
