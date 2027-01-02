---
name: mmu-pico2
description: Facts, layout, build/test commands and working rules for mmu-pico2, the no-PSRAM port of the RP2350 software MMU (libtlb_smmu) and the RP2350-UnixMixt µOS++ OS for the Raspberry Pi Pico 2 and the WeAct RP2350B (ARM and RISC-V roots). Load before building, testing, changing code or docs, or doing git work in this repository.
---

# mmu-pico2 (Pico 2 / WeAct RP2350B, no PSRAM)

One repository, one project tree at the root; stages are **branches**.
It is the no-PSRAM sibling of `~/Downloads/cortex-m33/cortex-m33-pico2`
(Waveshare RP2350-PiZero, 8 MB PSRAM): same OS and MMU, smaller memory
map: no PSRAM, so the VRAM L2 tables and the swap tier live in SRAM / on
the SD card. Code and libraries run only from flash (linked there from the
SD card at `exec`); big data lives in VMEM (`docs/big_code_and_data.md`).

## Branches (each built on the previous one)

| Branch | What it adds |
|---|---|
| `pico2-port` | the port: Pico 2 / WeAct profiles, no PSRAM |
| `dyn-share-stream_reloc` | fixed-VA shared libraries, SCL streamed relocation |
| `dyn-code-share-reloc` | code paging in a 64 KB SRAM code arena (removed again in `code-in-flash`) |
| `code-in-flash` | code only in flash, big data in VMEM, libraries from the SD card, the `bigcpp` test |
| `exec-lib-select` | `exec -l LIB ... APP`: the library chosen at exec (fixture `libs/alt`); merged into `code-in-flash` |
| `main` | the stages up to `code-in-flash` |
| `nemotron` | the latest work on the older µOS++, ahead of `main`: a fault ends only the app, `kill -9`, files and pipes, swap I/O without the lock, user mode (`exec -u`) on both roots |

This tree is the µOS++ 8.1 port: branch `smp-8.1`, made from `nemotron`; new
work goes on it. Remotes: `origin` = `/home/dan/Downloads/GIT/mmu-pico2-smp-8.x.git`
(local, bare, branch `smp-8.1`); `github` = `dan-maio/smmu-pico2-smp-8.x`,
**public**, its `main` = this `smp-8.1`. Ask before every commit and push.
"Push" means both, in the same step: `git push origin smp-8.1` and
`git push github smp-8.1:main` (another branch keeps its name on both), after
checking that the diff holds no password or key. Never leave GitHub behind.

## Two boards, one source

| | Pico 2 (default) | WeAct RP2350B |
|---|---|---|
| Parameters | `os_config.json` | `os_config-weact-rp2350.json` |
| Presets / build folders | `arm`, `riscv` | `weact-arm`, `weact-riscv` |
| Flash | 4 MB | 16 MB |
| `shell.sh` | `--board pico2` | `--board weact-rp2350` |

Probe: Raspberry Pi Debug Probe (CMSIS-DAP, 2e8a:000c). microSD on SPI0
GPIO16-19 (12 MHz by default; the agy firmware tries 25 MHz at the start and
uses 12 if the test fails); UART0 GPIO0/1. Details:
`BUILD_AND_TEST_COMMANDS.md`, `README-PICO2.md`.

## Layout

- `tlb_smmu/` — the software MMU (Soft-TLB, VMAs, swap, MPU/PMP trap +
  instruction emulation, ports).
- `tests/rp2350-unix-lite/main.cpp` — OS kernel/shell/loader/self-test
  (very large; search, don't read whole). Parts of it, included once:
  `app_end.hpp` (faults, `kill -9`), `app_files.hpp` (files, pipes),
  `user_mode.hpp` (user mode), `selftest_sys.hpp` (their checks).
- `tests/rp2350-unix-mixt/` — apps, libraries, guest supervisor, board
  test scripts (`mux.py`, `test-shell.py`), host tests (`host/`).

- `cmake/os-config.cmake` turns the JSON profile into `gen/os_config.h`.
- `patches/` — history, nothing is applied: the pinned commits of the µOS++ 8.1
  branches hold all of them since 1 January 2027 (the `merged/` folders: kernel
  0001–0009, RISC-V port 0001–0002, Cortex-M port 0001–0002). SCL 7 and common-elf-reader 1 are history too (on
  SCL's `master`). `patches.md` explains each patch. A new local change can be tried as
  `patches/<package>/<name>.patch`: `scripts/clone-deps.sh` applies it.

## µOS++ 8.1: pins and rules

- `scripts/clone-deps.sh` pins the commits (kernel `3bb1a342`, Cortex-M port
  `734dcbe3`, RISC-V port `b3df38b3`, with `hrclock` fixed on
  core 1), those of the suite. On 2027-01-01
  the six images of both projects were byte for byte the same without patches as
  with them, and the board runs passed: Pico 2 Arm 219 / 0, RISC-V 219 / 0.
  On 2027-01-02 the WeAct passed too: Arm 219 / 0, RISC-V 219 / 0.
- **This branch, `agy-tlb-smmu-symdb-8.x`,** made from `agy-tlb-smmu-shared-8.x`, has the smaller runtime `agy-shlib/`
  (load the `agy-shlib` skill for it) next to the OS of `smp-8.1`. It holds the
  change that ends the patches, so its builds apply none; delete an older
  `build/xpacks` once. Do not switch the branch or merge it without asking.
- **The SD card's lock cannot be taken twice by one core.** After a fault in a transfer
  the next transfer starts the card again with the lock held, so `tlb_sd_init()` reads
  only with `sd_read_raw()`, never with `tlb_sd_read_sectors()` (fixed 2027-01-02). The
  check "files work after it" in `selftest_sys.hpp` asks for such a restart.
- **A patch that µOS++ takes in** moves to `patches/<package>/merged/`, in the
  same commit as the pin that holds it: applied twice, or not at all, the build
  is wrong. Do not delete it. To check: the pinned commit's `include/`, `src/` and
  board files with the patches left must be the same as before. After a move of a
  pin, rename or delete `build/xpacks`: an old clone is kept, with only a warning.
- **A core number, or data chosen by it, read with interrupts on is a race:** the
  thread can move to the other core between the two reads. Get the current
  thread with `cur_thread ()` (`main.cpp`; it masks the interrupts), not with
  `scheduler::current_thread ()`, which takes the kernel's lock.
- Such a race may never show on a board. It was found with a local QEMU model of
  the RP2350 (`~/Desktop/rp2350-race-fixes-and-qemu-model/`, not in this
  repository); with the fix the ARM root of `mmu-pico2` gives 219 / 0 there.

## User mode (`docs/TLB-SMMU-MIXT.md`, 6.4)

`exec -u app`, or `UNIX_APP_NEEDS (.flags = UNIX_NEEDS_USER)`: a native app
without privilege; the same code as in `cortex-m33-pico2` (`user_mode.hpp`).
ARM: `CONTROL.nPRIV`, MPU regions 2-7, `svc`. RISC-V: U-mode, `ecall`; PMP
(NAPOT only) entry 0 = the window, 1 = shuts µOS++'s code (gated block,
padded to 128 KB), 2-5 = pieces of the app's blocks loaded on demand, 6 =
the flash, 7 = refuse the rest. `malloc`/`new`, `atexit`, static guards
(`user_gated`) and a second thread (`user_thread_prepare`) work in it; both
roots: the µOS++ API through a fault gate (µOS++ code in `__uos_gated_*`,
not executable for the app; `tlb_port_user_call`; RISC-V also
`tlb_port_user_csr` for inline µOS++ CSRs, OS data reads emulated);
`scheduler::lock` from user mode keeps a flag only; timers refused. C++
exceptions run in the app's thread; `__cxa_get_globals` (state in
`user_t::eh`), `__cxa_allocate/free_exception` and the table lookup (ARM
`__gnu_Unwind_Find_exidx`, RISC-V `_Unwind_Find_FDE`, `--wrap`) are gated
(`EH_GATED`). Guests too, also with libraries and a growing heap. On the Pico 2 (28 December 2026, with these,
`uosapi`, `cppeh` and `eh-cppeh-ehx` with its libraries in the image via
EXTRA_APPS, `brd.sh pico2`): ARM 219 / 0, RISC-V 219 / 0; WeAct ARM 219 / 0, RISC-V 219 / 0.
The same on µOS++ 8.1 with the race fix (31 December 2026), both boards, both roots; the Pico 2 again without patches (1 January 2027).

Hardware facts proven on the board (2026-12-28; datasheet says otherwise):
- Hazard3 `pmpaddr` reads back with bits 1:0 = 0: compare with `| 3u`.
- An AMO on PSRAM never completes (no exclusive access there; the core
  retries forever and cannot be halted): user PSRAM pieces are read-only in
  the PMP and their AMOs are emulated in the trap (`rv_psram_amo`).
- An AMO of a RISC-V guest in user mode on Core 1 of the ARM root may never
  complete on SRAM either (WeAct, `guard amo c`). So RISC-V apps and
  libraries are built `rv32imc` (no A): an atomic is a call of
  `__atomic_*_4`, which `rv_sup` (`rv_rt.c`, through the gate) or the RISC-V
  root's `g_app_exports` does. Never add the A extension back to app flags;
  `rv_sup` has no A either, so `__atomic_*` builtins in it call themselves.
- Decisions, not open items: the RISC-V stack gap is kept (a 4 KB empty
  guard per user stack is not worth it, `TLB-SMMU-MIXT.md` 6.4); the
  `_Unwind_DeleteException` M-mode gate is permanent (without it the guest
  hangs).

- Whatever the OS does for such an app (system call, emulated access) must
  check the app's pointers first: it runs with the OS's rights.
- The kernel's trap entry and dispatcher of the RISC-V root run from SRAM
  (`root-rv/unix_rv.ld`): in flash they compete with the app for the 16 KB
  XIP cache.

## Build

```sh
export PATH="$PWD/xpacks/.bin:$PATH"
[ -f build/xpacks/@micro-os-plus/micro-os-plus-iii/CMakeLists.txt ] || scripts/clone-deps.sh
for p in arm riscv weact-arm weact-riscv; do cmake --preset $p && cmake --build --preset $p; done
```

Build all four after a change to shared code. SRAM is the scarce resource
here (no PSRAM): watch `region RAM overflowed` and the pool/frame budget.

## Host tests (no board)

```sh
make -C tests/rp2350-unix-mixt/host test     # apps/libraries on Linux, bigcpp included
```

## Board tests: the user runs them

- Never open the serial port (`/dev/ttyACM*`); the terminal is the user's.
- Don't flash or run `shell.sh`, `mux.py`, `test-shell.py`, `xfer.py`,
  `term.py` unless the user asks for a board test in this conversation.
  Normally ask them to run `./shell.sh --root arm --all` /
  `./shell.sh --root riscv --all` (and `--test`) and paste the output.
- When asked to test on the board yourself: build as `shell.sh` does,
  flash with OpenOCD, and read the self-test counters `s_pass`/`s_fail`
  over SWD (ARM: `mdw` on `rp2350.cm0`; RISC-V root: the Debug Module's
  system bus through `dap create ... -adiv6`, AP 0xa000, registers at
  0xd04/0xd0c), never through the UART.
- The boot self-test is short on these boards (`PICO2_NO_PSRAM`): it ends,
  then the board waits in the interactive shell. with `--all` and the test apps (`brd.sh pico2`; `bigcpp` runs near the end, about 2
  minutes), `s_pass` stops at **219 on the ARM root, 219 on the
  RISC-V root**, with `s_fail` 0: that is a complete pass, not a hang.
  `g_current_check` holds the name of the last check; read it over SWD
  before calling the board stuck. The full tests are the UART ones
  (`./shell.sh --test`: `mux.py --test`, `test-shell.py`).
- Take the user's reported results as given.
- The OS must not depend on a probe being attached.

## Tests, docs, rules

- Smart tests: deterministic, faults injected in software, every case swept
  (`check(cond, "text")` in the boot self-test). Update the check counts in
  the docs when adding checks.
- After changing a `.md`: `sh docs/build-pdf.sh`, then keep only the PDFs
  whose source changed (`git checkout --` the rest, and `docs/figures`).
- Analyse before changing; don't guess; ask when unclear. Explain plainly.
- Commits end with `Co-Authored-By: Claude Opus 5.6 <noreply@anthropic.com>`.
- Stop only processes you started; temporary files outside the tree.
- Board runs: follow "Before every run" in `~/.claude/skills/board-test/SKILL.md`
  (ask which boards are on, one `brd.sh` per board, build every preset
  before flashing, hands off the probe while a run goes, stop after 2
  failed runs). Never blame the card or the board without proof.
- Ask before commit and push (remotes: see "Branches").
